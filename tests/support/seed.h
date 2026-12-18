#ifndef SQLITE_MT_TESTS_SUPPORT_SEED_H
#define SQLITE_MT_TESTS_SUPPORT_SEED_H

// Seeds for randomized tests. CI uses fixed seeds; SQLITE_MT_SEED=<n>
// replays one seed, named in every failure message.

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string>

namespace sqlite_mt {
namespace test_support {

// SQLITE_MT_SEED from the environment: unset or empty means "use the CI
// seeds"; otherwise it must be a decimal number or 0x-prefixed hex.
// Anything else fails the test with a clear message instead of guessing.
inline std::optional<std::uint64_t> parse_seed(const std::string& text, std::string* error) {
  const bool hex = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
  const std::string digits = hex ? text.substr(2) : text;
  const std::string allowed = hex ? "0123456789abcdefABCDEF" : "0123456789";
  if (digits.empty() || digits.find_first_not_of(allowed) != std::string::npos) {
    *error = "SQLITE_MT_SEED must be a decimal number or 0x-prefixed hex: '" + text + "'";
    return std::nullopt;
  }
  try {
    return std::stoull(digits, nullptr, hex ? 16 : 10);
  } catch (const std::out_of_range&) {
    *error = "SQLITE_MT_SEED does not fit in 64 bits: '" + text + "'";
    return std::nullopt;
  }
}

inline std::string seed_variable() {
#if defined(_MSC_VER)
  char* raw = nullptr;
  std::size_t length = 0;
  if (_dupenv_s(&raw, &length, "SQLITE_MT_SEED") != 0 || raw == nullptr) return "";
  const std::string text(raw);
  std::free(raw);
  return text;
#else
  const char* raw = std::getenv("SQLITE_MT_SEED");
  return raw == nullptr ? std::string() : std::string(raw);
#endif
}

}  // namespace test_support
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_SUPPORT_SEED_H
