// Canonical JSON (schemas/README.md §3; same output as tools/schemas/canonicalize.py and Swift CanonicalJSON)
// and the v1 spot key (§4).
#include <array>
#include <charconv>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <stdexcept>

#include "spot/json.hpp"
#include "spot/spot.hpp"

namespace gs::spot {

namespace {

void put_string(std::string& o, const std::string& s) {
  o += '"';
  for (unsigned char c : s) {
    switch (c) {
      case '"':
        o += "\\\"";
        break;
      case '\\':
        o += "\\\\";
        break;
      case '\b':
        o += "\\b";
        break;
      case '\f':
        o += "\\f";
        break;
      case '\n':
        o += "\\n";
        break;
      case '\r':
        o += "\\r";
        break;
      case '\t':
        o += "\\t";
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          o += buf;
        } else {
          o += char(c);
        }
    }
  }
  o += '"';
}

}  // namespace

// Python repr() of a float: shortest round-trip digits; positional when -4 <= exponent < 16, else
// d[.ddd]e+XX with at least two exponent digits.
std::string canonical_number(double v) {
  if (!std::isfinite(v)) throw std::invalid_argument("non-finite number");
  if (v == std::floor(v) && std::fabs(v) < 9007199254740992.0) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%lld", (long long)v);
    return buf;
  }
  char buf[64];
  const auto r = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::scientific);
  std::string sci(buf, r.ptr);  // e.g. "-1.2345e-07"
  const size_t e = sci.find('e');
  std::string mant = sci.substr(0, e);
  const int exp = std::stoi(sci.substr(e + 1));
  std::string sign;
  if (!mant.empty() && mant[0] == '-') {
    sign = "-";
    mant.erase(0, 1);
  }
  std::string digits;
  for (char c : mant)
    if (c != '.') digits += c;
  if (exp >= -4 && exp < 16) {
    std::string out;
    if (exp < 0) {
      out = "0." + std::string(size_t(-exp - 1), '0') + digits;
    } else if (size_t(exp) + 1 >= digits.size()) {
      out = digits + std::string(size_t(exp) + 1 - digits.size(), '0') + ".0";
    } else {
      out = digits.substr(0, size_t(exp) + 1) + "." + digits.substr(size_t(exp) + 1);
    }
    return sign + out;
  }
  std::string out = digits.substr(0, 1);
  if (digits.size() > 1) out += "." + digits.substr(1);
  char eb[16];
  std::snprintf(eb, sizeof eb, "e%c%02d", exp < 0 ? '-' : '+', std::abs(exp));
  return sign + out + eb;
}

void canonical_dump(const json& j, std::string& o) {
  switch (j.type()) {
    case json::value_t::null:
      o += "null";
      break;
    case json::value_t::boolean:
      o += j.get<bool>() ? "true" : "false";
      break;
    case json::value_t::number_integer:
      o += std::to_string(j.get<int64_t>());
      break;
    case json::value_t::number_unsigned:
      o += std::to_string(j.get<uint64_t>());
      break;
    case json::value_t::number_float:
      o += canonical_number(j.get<double>());
      break;
    case json::value_t::string:
      put_string(o, j.get_ref<const std::string&>());
      break;
    case json::value_t::array: {
      o += '[';
      bool first = true;
      for (const json& x : j) {
        if (!first) o += ',';
        first = false;
        canonical_dump(x, o);
      }
      o += ']';
      break;
    }
    case json::value_t::object: {
      // nlohmann's object is a std::map: keys in byte order, which for UTF-8 is code point order.
      o += '{';
      bool first = true;
      for (auto it = j.begin(); it != j.end(); ++it) {
        if (it.value().is_null()) continue;
        if (!first) o += ',';
        first = false;
        put_string(o, it.key());
        o += ':';
        canonical_dump(it.value(), o);
      }
      o += '}';
      break;
    }
    default:
      throw std::invalid_argument("unsupported JSON value");
  }
}

std::string canonical(const json& j) {
  std::string o;
  canonical_dump(j, o);
  return o;
}

std::string canonicalize(const std::string& json_text) {
  json j;
  try {
    j = json::parse(json_text);
  } catch (const json::exception& e) {
    throw std::invalid_argument(std::string("not JSON: ") + e.what());
  }
  return canonical(j);
}

namespace {

// SHA-256 (FIPS 180-4). Portable replacement for CommonCrypto's CC_SHA256 (docs/design/multiplatform.md);
// the spot key is part of saved files, so tests pin it against standard vectors.
std::array<unsigned char, 32> sha256(const std::string& msg) {
  static constexpr uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };

  // Padding: 0x80, zeros to 56 mod 64, then the bit length as a big-endian 64-bit integer.
  std::string m = msg;
  const uint64_t bits = uint64_t(msg.size()) * 8;
  m += char(0x80);
  while (m.size() % 64 != 56) m += char(0);
  for (int i = 7; i >= 0; --i) m += char((bits >> (8 * i)) & 0xff);

  for (size_t off = 0; off < m.size(); off += 64) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      const auto* b = reinterpret_cast<const unsigned char*>(m.data() + off + 4 * size_t(i));
      w[i] = uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | uint32_t(b[3]);
    }
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      hh = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
  }
  std::array<unsigned char, 32> out{};
  for (int i = 0; i < 8; ++i)
    for (int j = 0; j < 4; ++j) out[size_t(4 * i + j)] = (unsigned char)(h[i] >> (24 - 8 * j));
  return out;
}

}  // namespace

std::string sha256_hex(const std::string& bytes) {
  const std::array<unsigned char, 32> d = sha256(bytes);
  static const char* hex = "0123456789abcdef";
  std::string s;
  for (unsigned char c : d) {
    s += hex[c >> 4];
    s += hex[c & 15];
  }
  return s;
}

std::string spot_key_v1(const std::string& normalized_json) {
  return std::to_string(kSpotKeyVersion) + ":" + sha256_hex(normalized_json).substr(0, 32);
}

}  // namespace gs::spot
