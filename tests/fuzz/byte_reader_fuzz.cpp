// libFuzzer target for the bounded byte codec (roadmap M1-4; FR-DUR-05,
// INV-10, NFR-SEC-01). The input is both the data and the sequence of read
// operations, so the fuzzer explores arbitrary interleavings. Any violated
// invariant aborts, which libFuzzer reports as a crash with the input.

#include "core/bytes.h"
#include "core/crc32c.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

void require(bool condition, const char* what) {
  if (!condition) {
    std::fprintf(stderr, "byte_reader_fuzz: invariant violated: %s\n", what);
    std::abort();
  }
}

void check_reader(const std::uint8_t* data, std::size_t size) {
  using multisqlite::ByteReader;
  using multisqlite::ByteView;
  using multisqlite::ByteWriter;

  ByteReader r(data, size);
  // Bounded number of steps so every input finishes quickly.
  for (int step = 0; step < 4096; ++step) {
    require(r.position() <= size, "position within input");
    require(r.position() + r.remaining() == size, "position + remaining == size");
    const auto op = r.read_u8();
    if (!op.ok()) break;

    const std::size_t before = r.position();
    bool ok = false;
    switch (op.value() % 8) {
      case 0: ok = r.read_u8().ok(); break;
      case 1: ok = r.read_u16_le().ok(); break;
      case 2: ok = r.read_u32_le().ok(); break;
      case 3: ok = r.read_u64_le().ok(); break;
      case 4: {
        const auto v = r.read_varint();
        ok = v.ok();
        if (ok) {
          // Canonical round trip: re-encoding gives exactly the bytes read.
          std::array<std::uint8_t, multisqlite::kMaxVarintSize> buffer{};
          ByteWriter w(buffer.data(), buffer.size());
          require(w.write_varint(v.value()).ok(), "re-encode varint");
          require(w.position() == r.position() - before, "varint length");
          require(std::memcmp(buffer.data(), data + before, w.position()) == 0,
                  "varint bytes");
        }
        break;
      }
      case 5: ok = r.read_signed_varint().ok(); break;
      case 6: {
        // Length taken from the input itself, as a corrupt record would.
        const auto n = r.read_u16_le();
        if (!n.ok()) break;
        const std::size_t at = r.position();
        const auto bytes = r.read_bytes(n.value());
        ok = bytes.ok();
        if (ok) {
          require(bytes.value().data() == data + at, "view points into input");
          require(bytes.value().size() == n.value(), "view size");
        } else {
          require(r.position() == at, "failed read_bytes keeps position");
        }
        continue;
      }
      case 7: ok = r.skip(op.value() / 8).ok(); break;
    }
    if (!ok) {
      require(r.position() == before, "failed read keeps position");
    } else {
      require(r.position() > before || op.value() % 8 == 7, "successful read advances");
    }
  }
}

void check_crc(const std::uint8_t* data, std::size_t size) {
  const std::uint32_t whole = multisqlite::crc32c(data, size);
  const std::size_t split = size == 0 ? 0 : data[0] % (size + 1);
  const std::uint32_t parts = multisqlite::crc32c_extend(
      multisqlite::crc32c(data, split), data + split, size - split);
  require(whole == parts, "crc32c_extend over two parts equals whole");
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  check_reader(data, size);
  check_crc(data, size);
  return 0;
}
