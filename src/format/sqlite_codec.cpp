#include "format/sqlite_codec.h"

#include "core/check.h"

#include <cmath>
#include <cstring>

namespace sqlite_mt {
namespace sqlite_format {
namespace {

constexpr Status kTruncatedVarint(StatusCode::kCorrupt, "varint runs past the end of its data");
constexpr Status kBadHeaderSize(StatusCode::kCorrupt, "record header size out of range");
constexpr Status kHeaderOverrun(StatusCode::kCorrupt, "record serial types overrun the header");
constexpr Status kValueTooLong(StatusCode::kCorrupt, "record value longer than its data");
constexpr Status kBodySizeMismatch(StatusCode::kCorrupt, "record values do not end at its size");

// Byte widths of the integer serial types 1..6.
constexpr std::size_t kIntegerWidth[7] = {0, 1, 2, 3, 4, 6, 8};

std::int64_t sign_extend(std::uint64_t value, std::size_t width) noexcept {
  if (width == 8) return static_cast<std::int64_t>(value);
  const std::uint64_t sign = std::uint64_t{1} << (width * 8 - 1);
  return static_cast<std::int64_t>((value ^ sign) - sign);
}

std::uint64_t double_bits(double value) noexcept {
  std::uint64_t bits;
  std::memcpy(&bits, &value, sizeof bits);
  return bits;
}

}  // namespace

std::uint64_t get_be(const std::uint8_t* p, std::size_t width) noexcept {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < width; ++i) value = (value << 8) | p[i];
  return value;
}

void put_be(std::uint64_t value, std::size_t width, std::uint8_t* out) noexcept {
  for (std::size_t i = width; i > 0; --i) {
    out[i - 1] = static_cast<std::uint8_t>(value & 0xFF);
    value >>= 8;
  }
}

std::size_t varint_size(std::uint64_t value) noexcept {
  if (value > (std::uint64_t{1} << 56) - 1) return 9;  // needs the 8-bit ninth byte
  std::size_t size = 1;
  while (value > 0x7F) {
    value >>= 7;
    ++size;
  }
  return size;
}

std::size_t put_varint(std::uint64_t value, std::uint8_t* out) noexcept {
  const std::size_t size = varint_size(value);
  if (size == 9) {
    out[8] = static_cast<std::uint8_t>(value & 0xFF);
    value >>= 8;
    for (std::size_t i = 8; i > 0; --i) {
      out[i - 1] = static_cast<std::uint8_t>((value & 0x7F) | 0x80);
      value >>= 7;
    }
    return 9;
  }
  for (std::size_t i = size; i > 0; --i) {
    out[i - 1] = static_cast<std::uint8_t>((value & 0x7F) | (i == size ? 0x00 : 0x80));
    value >>= 7;
  }
  return size;
}

Result<Varint> get_varint(const std::uint8_t* p, std::size_t available) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    if (i == available) return kTruncatedVarint;
    value = (value << 7) | (p[i] & 0x7F);
    if ((p[i] & 0x80) == 0) return Varint{value, i + 1};
  }
  if (available < 9) return kTruncatedVarint;
  return Varint{(value << 8) | p[8], 9};
}

bool operator==(const Value& a, const Value& b) noexcept {
  if (a.type != b.type) return false;
  switch (a.type) {
    case Value::Type::kNull: return true;
    case Value::Type::kInteger: return a.integer == b.integer;
    case Value::Type::kReal: return double_bits(a.real) == double_bits(b.real);
    case Value::Type::kText:
    case Value::Type::kBlob: return a.bytes == b.bytes;
  }
  return false;
}

std::uint64_t serial_type(const Value& value, std::uint32_t schema_format) noexcept {
  switch (value.type) {
    case Value::Type::kNull: return 0;
    case Value::Type::kInteger: {
      const std::int64_t v = value.integer;
      if (schema_format >= 4 && (v == 0 || v == 1)) return v == 0 ? 8 : 9;
      if (v >= -128 && v <= 127) return 1;
      if (v >= -32768 && v <= 32767) return 2;
      if (v >= -8388608 && v <= 8388607) return 3;
      if (v >= -2147483648LL && v <= 2147483647LL) return 4;
      if (v >= -(std::int64_t{1} << 47) && v <= (std::int64_t{1} << 47) - 1) return 5;
      return 6;
    }
    case Value::Type::kReal: return std::isnan(value.real) ? 0 : 7;
    case Value::Type::kText: return value.bytes.size() * 2 + 13;
    case Value::Type::kBlob: return value.bytes.size() * 2 + 12;
  }
  return 0;
}

Result<std::size_t> serial_type_size(std::uint64_t type, std::size_t limit) {
  if (type <= 6) return kIntegerWidth[type];
  if (type == 7) return std::size_t{8};
  if (type == 8 || type == 9) return std::size_t{0};
  if (type == 10 || type == 11) return std::size_t{0};  // reserved: NULL, as SQLite reads them
  const std::uint64_t length = (type - 12) / 2;
  if (length > limit) return kValueTooLong;
  return static_cast<std::size_t>(length);
}

std::string encode_record(const std::vector<Value>& values, std::uint32_t schema_format) {
  std::vector<std::uint64_t> types;
  types.reserve(values.size());
  std::size_t types_size = 0;
  std::size_t body_size = 0;
  for (const Value& value : values) {
    const std::uint64_t type = serial_type(value, schema_format);
    types.push_back(type);
    types_size += varint_size(type);
    body_size += serial_type_size(type).value();
  }
  // The header size counts its own varint.
  std::size_t header_size = types_size + 1;
  while (varint_size(header_size) != header_size - types_size) {
    header_size = types_size + varint_size(header_size);
  }

  std::string record(header_size + body_size, '\0');
  auto* out = reinterpret_cast<std::uint8_t*>(&record[0]);
  std::size_t at = put_varint(header_size, out);
  for (const std::uint64_t type : types) at += put_varint(type, out + at);
  for (std::size_t i = 0; i < values.size(); ++i) {
    const Value& value = values[i];
    const std::uint64_t type = types[i];
    if (type >= 1 && type <= 6) {
      put_be(static_cast<std::uint64_t>(value.integer), kIntegerWidth[type], out + at);
      at += kIntegerWidth[type];
    } else if (type == 7) {
      put_be(double_bits(value.real), 8, out + at);
      at += 8;
    } else if (type >= 12) {
      if (!value.bytes.empty()) std::memcpy(out + at, value.bytes.data(), value.bytes.size());
      at += value.bytes.size();
    }
  }
  SQLITE_MT_CHECK(at == record.size(), "record encoding size mismatch");
  return record;
}

Result<std::vector<Value>> decode_record(const std::uint8_t* data, std::size_t size) {
  std::vector<Value> values;
  const Status decoded = decode_record_into(data, size, &values);
  if (!decoded.ok()) return decoded;
  return values;
}

Status decode_record_into(const std::uint8_t* data, std::size_t size, std::vector<Value>* values,
                          const std::vector<bool>* wanted) {
  values->clear();
  // An empty payload, or a header size of 0, is a record without columns:
  // SQLite never writes one but reads it so ("for historical reasons",
  // OP_Column), every column taking its default.
  if (size == 0) return Status::Ok();
  const Result<Varint> header = get_varint(data, size);
  if (!header.ok()) return header.status();
  const std::uint64_t header_size = header.value().value;
  if (header_size == 0) return Status::Ok();
  if (header_size < header.value().size || header_size > size) return kBadHeaderSize;
  if (header_size > kMaxRecordHeader) return kBadHeaderSize;

  // The serial types are checked first, all of them, so that a damaged
  // header is reported as such whatever the values; then read again beside
  // the values (no copy of them is kept).
  std::size_t columns = 0;
  std::size_t at = header.value().size;
  while (at < header_size) {
    const Result<Varint> type = get_varint(data + at, static_cast<std::size_t>(header_size) - at);
    if (!type.ok()) return kHeaderOverrun;
    ++columns;
    at += type.value().size;
  }

  values->reserve(columns);
  std::size_t type_at = header.value().size;
  at = static_cast<std::size_t>(header_size);
  for (std::size_t column = 0; column < columns; ++column) {
    const Varint type_varint = get_varint(data + type_at, static_cast<std::size_t>(header_size) - type_at).value();
    type_at += type_varint.size;
    const std::uint64_t type = type_varint.value;
    const Result<std::size_t> length = serial_type_size(type, size - at);
    if (!length.ok()) return length.status();
    const std::uint8_t* p = data + at;
    const std::size_t n = length.value();
    if (n > size - at) return kValueTooLong;
    at += n;
    if (wanted != nullptr && (column >= wanted->size() || !(*wanted)[column])) {
      values->push_back(Value::null());  // not read by the statement
      continue;
    }
    if (type == 0 || type == 10 || type == 11) {
      values->push_back(Value::null());
    } else if (type <= 6) {
      values->push_back(Value::of_integer(sign_extend(get_be(p, n), n)));
    } else if (type == 7) {
      double real;
      const std::uint64_t bits = get_be(p, 8);
      std::memcpy(&real, &bits, sizeof real);
      // SQLite reads NaN bits as NULL, so must we (a file written by another
      // tool, or a damaged one, can hold them).
      values->push_back(std::isnan(real) ? Value::null() : Value::of_real(real));
    } else if (type == 8 || type == 9) {
      values->push_back(Value::of_integer(type == 8 ? 0 : 1));
    } else if (type % 2 == 1) {
      values->push_back(Value::of_text(std::string(reinterpret_cast<const char*>(p), n)));
    } else {
      values->push_back(Value::of_blob(std::string(reinterpret_cast<const char*>(p), n)));
    }
  }
  if (at != size) return kBodySizeMismatch;
  return Status::Ok();
}

std::string utf16_to_utf8(std::string_view utf16, bool big_endian) {
  const auto unit_at = [&](std::size_t i) -> std::uint32_t {
    const auto b0 = static_cast<unsigned char>(utf16[i]);
    const auto b1 = static_cast<unsigned char>(utf16[i + 1]);
    return big_endian ? (std::uint32_t{b0} << 8) | b1 : (std::uint32_t{b1} << 8) | b0;
  };
  const std::size_t end = utf16.size() & ~std::size_t{1};  // an odd last byte is dropped
  std::string out;
  out.reserve(end * 2);
  for (std::size_t i = 0; i < end;) {
    std::uint32_t c = unit_at(i);
    i += 2;
    if (c >= 0xD800 && c < 0xE000 && i < end) {
      // As SQLite without SQLITE_REPLACE_INVALID_UTF: the next unit is taken
      // as the low half, whatever it is.
      const std::uint32_t c2 = unit_at(i);
      i += 2;
      c = (c2 & 0x03FF) + ((c & 0x003F) << 10) + (((c & 0x03C0) + 0x0040) << 10);
    }
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += static_cast<char>(0xC0 + ((c >> 6) & 0x1F));
      out += static_cast<char>(0x80 + (c & 0x3F));
    } else if (c < 0x10000) {
      out += static_cast<char>(0xE0 + ((c >> 12) & 0x0F));
      out += static_cast<char>(0x80 + ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 + (c & 0x3F));
    } else {
      out += static_cast<char>(0xF0 + ((c >> 18) & 0x07));
      out += static_cast<char>(0x80 + ((c >> 12) & 0x3F));
      out += static_cast<char>(0x80 + ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 + (c & 0x3F));
    }
  }
  return out;
}
}  // namespace sqlite_format
}  // namespace sqlite_mt
