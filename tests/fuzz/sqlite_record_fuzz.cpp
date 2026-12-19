// libFuzzer target for the SQLite format 3 decoders (roadmap M3-4;
// FR-DUR-05, NFR-SEC-01): any input is decoded as a varint and as a record
// without reading out of bounds; a record that decodes re-encodes to a
// record that decodes to the same values. A violated invariant aborts.

#include "format/sqlite_codec.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

void require(bool condition, const char* what) {
  if (!condition) {
    std::fprintf(stderr, "sqlite_record_fuzz: invariant violated: %s\n", what);
    std::abort();
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace sqlite_mt::sqlite_format;

  const auto varint = get_varint(data, size);
  if (varint.ok()) {
    require(varint.value().size >= 1 && varint.value().size <= size, "varint size in range");
    std::uint8_t buffer[kMaxVarintSize];
    const std::size_t written = put_varint(varint.value().value, buffer);
    const auto again = get_varint(buffer, written);
    require(again.ok() && again.value().value == varint.value().value, "varint round trip");
  }

  const auto record = decode_record(data, size);
  if (record.ok()) {
    const std::string encoded = encode_record(record.value());
    const auto decoded =
        decode_record(reinterpret_cast<const std::uint8_t*>(encoded.data()), encoded.size());
    require(decoded.ok(), "re-encoded record decodes");
    require(decoded.value().size() == record.value().size(), "same number of values");
    for (std::size_t i = 0; i < decoded.value().size(); ++i) {
      const Value& a = record.value()[i];
      require(!(a.type == Value::Type::kReal && a.real != a.real), "NaN decodes as NULL");
      require(a == decoded.value()[i], "same values after re-encoding");
    }
  }
  return 0;
}
