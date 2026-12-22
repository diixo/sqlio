#ifndef SQLITE_MT_TESTS_CONFORMANCE_DIGEST_H
#define SQLITE_MT_TESTS_CONFORMANCE_DIGEST_H

// MD5 (RFC 1321), as SQL Logic Test hashes query results, and SHA-256
// (FIPS 180-4), to check the SLT files against their published hashes.
// Test code only.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace sqlite_mt {
namespace conformance {

class Md5 {
 public:
  Md5();
  void add(std::string_view data);
  std::string hex();  // lower-case; the object is then spent

 private:
  void block(const unsigned char* p);
  std::uint32_t state_[4];
  std::uint64_t length_ = 0;
  unsigned char buffer_[64];
  std::size_t used_ = 0;
};

std::string sha256_hex(std::string_view data);

}  // namespace conformance
}  // namespace sqlite_mt

#endif  // SQLITE_MT_TESTS_CONFORMANCE_DIGEST_H
