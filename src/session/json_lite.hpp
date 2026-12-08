// Minimal JSON reader for the session layer (internal; the interim spot adapter and engine options).
// E4 brought the real spot parser (gs.spot/2 since MC0b) with JSON-pointer diagnostics; this one only reads well-formed text and
// throws std::invalid_argument with an offset otherwise.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gs::session::json {

struct Value {
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject } type = Type::kNull;
  bool b = false;
  double num = 0;
  std::string str;
  std::vector<Value> arr;
  struct Member;  // {first, second}: std::pair<std::string, Value> cannot hold the incomplete Value
                  // under libstdc++ (its default-constructibility check recurses)
  std::vector<Member> obj;

  bool is_null() const { return type == Type::kNull; }
  bool is_object() const { return type == Type::kObject; }
  bool is_array() const { return type == Type::kArray; }
  bool is_string() const { return type == Type::kString; }
  bool is_number() const { return type == Type::kNumber; }
  bool is_bool() const { return type == Type::kBool; }
  // Member or nullptr (also for non-objects).
  const Value* get(const std::string& k) const;
  // Member if present and not null.
  const Value* opt(const std::string& k) const;
};

struct Value::Member {
  std::string first;
  Value second;
  Member(std::string k, Value v) : first(std::move(k)), second(std::move(v)) {}
};

inline const Value* Value::get(const std::string& k) const {
  if (type != Type::kObject) return nullptr;
  for (const auto& [key, v] : obj)
    if (key == k) return &v;
  return nullptr;
}
inline const Value* Value::opt(const std::string& k) const {
  const Value* v = get(k);
  return v && !v->is_null() ? v : nullptr;
}

class Parser {
 public:
  explicit Parser(const std::string& s) : s_(s) {}
  Value parse() {
    Value v = value();
    ws();
    if (i_ != s_.size()) fail("trailing characters");
    return v;
  }

 private:
  [[noreturn]] void fail(const char* what) const {
    throw std::invalid_argument(std::string("JSON: ") + what + " at offset " + std::to_string(i_));
  }
  void ws() {
    while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\n' || s_[i_] == '\r' || s_[i_] == '\t')) ++i_;
  }
  bool lit(const char* t) {
    size_t n = 0;
    while (t[n]) ++n;
    if (s_.compare(i_, n, t) == 0) {
      i_ += n;
      return true;
    }
    return false;
  }
  Value value() {
    if (++depth_ > 64) fail("nesting too deep");
    ws();
    if (i_ >= s_.size()) fail("unexpected end");
    Value v;
    const char c = s_[i_];
    if (c == '{') {
      v.type = Value::Type::kObject;
      ++i_;
      ws();
      if (i_ < s_.size() && s_[i_] == '}') {
        ++i_;
      } else {
        for (;;) {
          ws();
          if (i_ >= s_.size() || s_[i_] != '"') fail("expected a key");
          std::string k = string();
          ws();
          if (i_ >= s_.size() || s_[i_] != ':') fail("expected ':'");
          ++i_;
          v.obj.emplace_back(std::move(k), value());
          ws();
          if (i_ < s_.size() && s_[i_] == ',') {
            ++i_;
            continue;
          }
          if (i_ < s_.size() && s_[i_] == '}') {
            ++i_;
            break;
          }
          fail("expected ',' or '}'");
        }
      }
    } else if (c == '[') {
      v.type = Value::Type::kArray;
      ++i_;
      ws();
      if (i_ < s_.size() && s_[i_] == ']') {
        ++i_;
      } else {
        for (;;) {
          v.arr.push_back(value());
          ws();
          if (i_ < s_.size() && s_[i_] == ',') {
            ++i_;
            continue;
          }
          if (i_ < s_.size() && s_[i_] == ']') {
            ++i_;
            break;
          }
          fail("expected ',' or ']'");
        }
      }
    } else if (c == '"') {
      v.type = Value::Type::kString;
      v.str = string();
    } else if (lit("true")) {
      v.type = Value::Type::kBool;
      v.b = true;
    } else if (lit("false")) {
      v.type = Value::Type::kBool;
    } else if (lit("null")) {
    } else if (c == '-' || (c >= '0' && c <= '9')) {
      const char* begin = s_.c_str() + i_;
      char* end = nullptr;
      v.type = Value::Type::kNumber;
      v.num = std::strtod(begin, &end);
      if (end == begin) fail("bad number");
      i_ += size_t(end - begin);
    } else {
      fail("unexpected character");
    }
    --depth_;
    return v;
  }
  std::string string() {
    std::string out;
    ++i_;  // opening quote
    while (i_ < s_.size() && s_[i_] != '"') {
      char c = s_[i_++];
      if (c == '\\') {
        if (i_ >= s_.size()) fail("bad escape");
        const char e = s_[i_++];
        switch (e) {
          case 'n': c = '\n'; break;
          case 't': c = '\t'; break;
          case 'r': c = '\r'; break;
          case 'b': c = '\b'; break;
          case 'f': c = '\f'; break;
          case 'u': {
            if (i_ + 4 > s_.size()) fail("bad \\u escape");
            const unsigned cp = unsigned(std::strtoul(s_.substr(i_, 4).c_str(), nullptr, 16));
            i_ += 4;
            if (cp < 0x80) {
              out += char(cp);
            } else if (cp < 0x800) {
              out += char(0xC0 | (cp >> 6));
              out += char(0x80 | (cp & 0x3F));
            } else {
              out += char(0xE0 | (cp >> 12));
              out += char(0x80 | ((cp >> 6) & 0x3F));
              out += char(0x80 | (cp & 0x3F));
            }
            continue;
          }
          default: c = e;
        }
      }
      out += c;
    }
    if (i_ >= s_.size()) fail("unterminated string");
    ++i_;
    return out;
  }

  const std::string& s_;
  size_t i_ = 0;
  int depth_ = 0;
};

inline Value parse(const std::string& s) { return Parser(s).parse(); }

// JSON string literal for `s` (quotes and escapes).
inline std::string quote(const std::string& s) {
  std::string o = "\"";
  for (const char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\t': o += "\\t"; break;
      case '\r': o += "\\r"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", unsigned(c));
          o += buf;
        } else {
          o += c;
        }
    }
  }
  return o + "\"";
}

}  // namespace gs::session::json
