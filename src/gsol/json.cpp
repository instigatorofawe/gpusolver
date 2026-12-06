#include "gsol/json.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>

namespace gs::solfile::json {

Value Value::boolean(bool b) {
  Value v;
  v.type_ = Type::kBool;
  v.b_ = b;
  return v;
}
Value Value::number(double d) {
  Value v;
  v.type_ = Type::kNumber;
  v.n_ = d;
  return v;
}
Value Value::string(std::string s) {
  Value v;
  v.type_ = Type::kString;
  v.s_ = std::move(s);
  return v;
}
Value Value::array(Array a) {
  Value v;
  v.type_ = Type::kArray;
  v.a_ = std::make_shared<Array>(std::move(a));
  return v;
}
Value Value::object(Object o) {
  Value v;
  v.type_ = Type::kObject;
  v.o_ = std::make_shared<Object>(std::move(o));
  return v;
}

namespace {
[[noreturn]] void type_error(std::string_view what, const char* want) {
  throw std::invalid_argument(std::string(what) + ": expected " + want);
}
}  // namespace

bool Value::as_bool(std::string_view what) const {
  if (type_ != Type::kBool) type_error(what, "a boolean");
  return b_;
}
double Value::as_number(std::string_view what) const {
  if (type_ != Type::kNumber) type_error(what, "a number");
  return n_;
}
int64_t Value::as_int(std::string_view what) const {
  if (type_ != Type::kNumber || n_ != std::floor(n_) || std::fabs(n_) > 9007199254740992.0)
    type_error(what, "an integer");
  return int64_t(n_);
}
const std::string& Value::as_string(std::string_view what) const {
  if (type_ != Type::kString) type_error(what, "a string");
  return s_;
}
const Value::Array& Value::as_array(std::string_view what) const {
  if (type_ != Type::kArray) type_error(what, "an array");
  return *a_;
}
const Value::Object& Value::as_object(std::string_view what) const {
  if (type_ != Type::kObject) type_error(what, "an object");
  return *o_;
}
Value::Array& Value::mutable_array() {
  if (type_ != Type::kArray) type_error("value", "an array");
  if (a_.use_count() > 1) a_ = std::make_shared<Array>(*a_);
  return *a_;
}
Value::Object& Value::mutable_object() {
  if (type_ != Type::kObject) type_error("value", "an object");
  if (o_.use_count() > 1) o_ = std::make_shared<Object>(*o_);
  return *o_;
}

const Value* Value::find(std::string_view key) const {
  if (type_ != Type::kObject) return nullptr;
  for (const auto& [k, v] : *o_)
    if (k == key) return &v;
  return nullptr;
}
const Value& Value::operator[](std::string_view key) const {
  static const Value kNull;
  const Value* v = find(key);
  return v ? *v : kNull;
}
void Value::set(std::string key, Value v) {
  Object& o = mutable_object();
  for (auto& [k, x] : o)
    if (k == key) {
      x = std::move(v);
      return;
    }
  o.emplace_back(std::move(key), std::move(v));
}

// ---------------------------------------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------------------------------------
namespace {

class Parser {
 public:
  explicit Parser(std::string_view t) : t_(t) {}

  Value run() {
    ws();
    Value v = value(0);
    ws();
    if (p_ != t_.size()) fail("trailing characters");
    return v;
  }

 private:
  [[noreturn]] void fail(const std::string& msg) const {
    throw ParseError("JSON: " + msg + " at offset " + std::to_string(p_));
  }
  void ws() {
    while (p_ < t_.size() && (t_[p_] == ' ' || t_[p_] == '\t' || t_[p_] == '\n' || t_[p_] == '\r')) ++p_;
  }
  bool eat(char c) {
    if (p_ < t_.size() && t_[p_] == c) {
      ++p_;
      return true;
    }
    return false;
  }
  void expect_word(std::string_view w) {
    if (t_.substr(p_, w.size()) != w) fail("unexpected token");
    p_ += w.size();
  }

  Value value(int depth) {
    if (depth > 128) fail("nesting too deep");
    if (p_ >= t_.size()) fail("unexpected end");
    const char c = t_[p_];
    if (c == '{') return object(depth);
    if (c == '[') return array(depth);
    if (c == '"') return Value::string(str());
    if (c == 't') {
      expect_word("true");
      return Value::boolean(true);
    }
    if (c == 'f') {
      expect_word("false");
      return Value::boolean(false);
    }
    if (c == 'n') {
      expect_word("null");
      return Value::null();
    }
    if (c == '-' || (c >= '0' && c <= '9')) return number();
    fail("unexpected character");
  }

  Value object(int depth) {
    ++p_;
    Value::Object o;
    ws();
    if (eat('}')) return Value::object(std::move(o));
    for (;;) {
      ws();
      if (p_ >= t_.size() || t_[p_] != '"') fail("expected a member name");
      std::string k = str();
      for (const auto& m : o)
        if (m.first == k) fail("duplicate key \"" + k + "\"");
      ws();
      if (!eat(':')) fail("expected ':'");
      ws();
      Value v = value(depth + 1);
      o.emplace_back(std::move(k), std::move(v));
      ws();
      if (eat(',')) continue;
      if (eat('}')) break;
      fail("expected ',' or '}'");
    }
    return Value::object(std::move(o));
  }

  Value array(int depth) {
    ++p_;
    Value::Array a;
    ws();
    if (eat(']')) return Value::array(std::move(a));
    for (;;) {
      ws();
      a.push_back(value(depth + 1));
      ws();
      if (eat(',')) continue;
      if (eat(']')) break;
      fail("expected ',' or ']'");
    }
    return Value::array(std::move(a));
  }

  static void utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
      out.push_back(char(cp));
    } else if (cp < 0x800) {
      out.push_back(char(0xC0 | (cp >> 6)));
      out.push_back(char(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(char(0xE0 | (cp >> 12)));
      out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(char(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(char(0xF0 | (cp >> 18)));
      out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(char(0x80 | (cp & 0x3F)));
    }
  }
  uint32_t hex4() {
    if (p_ + 4 > t_.size()) fail("bad \\u escape");
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = t_[p_++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= uint32_t(c - '0');
      else if (c >= 'a' && c <= 'f') v |= uint32_t(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= uint32_t(c - 'A' + 10);
      else fail("bad \\u escape");
    }
    return v;
  }
  std::string str() {
    ++p_;  // opening quote
    std::string out;
    for (;;) {
      if (p_ >= t_.size()) fail("unterminated string");
      const char c = t_[p_++];
      if (c == '"') break;
      if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (p_ >= t_.size()) fail("unterminated string");
      const char e = t_[p_++];
      switch (e) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          uint32_t cp = hex4();
          if (cp >= 0xD800 && cp < 0xDC00) {
            if (p_ + 2 > t_.size() || t_[p_] != '\\' || t_[p_ + 1] != 'u') fail("unpaired surrogate");
            p_ += 2;
            const uint32_t lo = hex4();
            if (lo < 0xDC00 || lo >= 0xE000) fail("unpaired surrogate");
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          } else if (cp >= 0xDC00 && cp < 0xE000) {
            fail("unpaired surrogate");
          }
          utf8(out, cp);
          break;
        }
        default: fail("bad escape");
      }
    }
    return out;
  }

  Value number() {
    const size_t start = p_;
    eat('-');
    if (eat('0')) {
    } else if (p_ < t_.size() && t_[p_] >= '1' && t_[p_] <= '9') {
      while (p_ < t_.size() && t_[p_] >= '0' && t_[p_] <= '9') ++p_;
    } else {
      fail("bad number");
    }
    if (eat('.')) {
      if (p_ >= t_.size() || t_[p_] < '0' || t_[p_] > '9') fail("bad number");
      while (p_ < t_.size() && t_[p_] >= '0' && t_[p_] <= '9') ++p_;
    }
    if (p_ < t_.size() && (t_[p_] == 'e' || t_[p_] == 'E')) {
      ++p_;
      if (!eat('+')) eat('-');
      if (p_ >= t_.size() || t_[p_] < '0' || t_[p_] > '9') fail("bad number");
      while (p_ < t_.size() && t_[p_] >= '0' && t_[p_] <= '9') ++p_;
    }
    double d = 0;
    const auto r = std::from_chars(t_.data() + start, t_.data() + p_, d);
    if (r.ec != std::errc() || !std::isfinite(d)) fail("number out of range");
    return Value::number(d);
  }

  std::string_view t_;
  size_t p_ = 0;
};

void write(const Value& v, std::string& out) {
  switch (v.type()) {
    case Value::Type::kNull: out += "null"; break;
    case Value::Type::kBool: out += v.as_bool() ? "true" : "false"; break;
    case Value::Type::kNumber: out += canonical_number(v.as_number()); break;
    case Value::Type::kString: out += quote(v.as_string()); break;
    case Value::Type::kArray: {
      out.push_back('[');
      bool first = true;
      for (const Value& x : v.as_array()) {
        if (!first) out.push_back(',');
        first = false;
        write(x, out);
      }
      out.push_back(']');
      break;
    }
    case Value::Type::kObject: {
      std::vector<const std::pair<std::string, Value>*> m;
      for (const auto& kv : v.as_object())
        if (!kv.second.is_null()) m.push_back(&kv);
      // Byte order of UTF-8 equals code point order.
      std::sort(m.begin(), m.end(), [](auto* a, auto* b) { return a->first < b->first; });
      out.push_back('{');
      bool first = true;
      for (auto* kv : m) {
        if (!first) out.push_back(',');
        first = false;
        out += quote(kv->first);
        out.push_back(':');
        write(kv->second, out);
      }
      out.push_back('}');
      break;
    }
  }
}

}  // namespace

Value parse(std::string_view text) { return Parser(text).run(); }

std::string canonical(const Value& v) {
  std::string out;
  write(v, out);
  return out;
}

std::string canonical_number(double d) {
  if (!std::isfinite(d)) throw std::invalid_argument("JSON: non-finite number");
  if (d == std::floor(d) && std::fabs(d) < 9007199254740992.0) return std::to_string(int64_t(d));
  char buf[64];
  const auto r = std::to_chars(buf, buf + sizeof buf, d);
  return std::string(buf, r.ptr);
}

std::string quote(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (const char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          static constexpr char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out.push_back(kHex[(c >> 4) & 0xF]);
          out.push_back(kHex[c & 0xF]);
        } else {
          out.push_back(c);
        }
    }
  }
  out.push_back('"');
  return out;
}

}  // namespace gs::solfile::json
