// Canonical JSON (schemas/README.md §3; same output as tools/schemas/canonicalize.py and Swift CanonicalJSON)
// and the v1 spot key (§4).
#include <CommonCrypto/CommonDigest.h>

#include <charconv>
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

std::string sha256_hex(const std::string& bytes) {
  unsigned char d[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(bytes.data(), CC_LONG(bytes.size()), d);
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
