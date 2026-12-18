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

// MULTISQLITE_SEED from the environment, if set and numeric.
std::optional<std::uint64_t> seed_from_environment() {
#if defined(_MSC_VER)
  char* raw = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&raw, &length, "MULTISQLITE_SEED") != 0 || raw == nullptr) return std::nullopt;
  const std::string text(raw);
  std::free(raw);
#else
  const char* raw = std::getenv("MULTISQLITE_SEED");
  if (raw == nullptr) return std::nullopt;
  const std::string text(raw);
#endif
  if (text.empty()) return std::nullopt;
  return std::stoull(text, nullptr, 0);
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
    return check(table_.put(key, value) == model_.put(key, value),
                 "put(" + describe(key) + ") returned a different 'inserted'");
  }

  std::string step_erase() {
    const std::string key = random_key();
    return check(table_.erase(key) == model_.erase(key),
                 "erase(" + describe(key) + ") returned a different 'existed'");
  }

  std::string step_get() {
    const std::string key = random_key();
    return check(table_.get(key) == model_.get(key), "get(" + describe(key) + ") differs");
  }

  KeyRange random_range() {
    switch (rng_() % 5) {
      case 0: return KeyRange::all();
      case 1: return KeyRange::from(random_key());
      case 2: return KeyRange::before(random_key());
      case 3: return KeyRange::between(random_key(), random_key());  // may be inverted
      default: return KeyRange::all().resume_after(random_key());   // exclusive start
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
  if (const auto replay = seed_from_environment()) seeds = {*replay};
  for (const std::uint64_t seed : seeds) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    const std::string error = Runner(seed).run();
    EXPECT_EQ(error, "");
  }
}

// The model itself, on hand-picked cases: if it were wrong, the property
// test above could agree with a wrong table.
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
