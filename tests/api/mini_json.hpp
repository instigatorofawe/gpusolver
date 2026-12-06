// Minimal JSON reader for test fixtures (tests only; the engine's parser arrives with E4).
#pragma once

#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace gs::test::json {

struct Value {
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject } type = Type::kNull;
  bool b = false;
  double num = 0;
  std::string str;
  std::vector<Value> arr;
  struct Member;  // {first, second}: std::pair<std::string, Value> cannot hold the incomplete Value
                  // under libstdc++ (its default-constructibility check recurses)
  std::vector<Member> obj;  // insertion order kept

  bool has(const std::string& k) const;
  const Value& operator[](const std::string& k) const;
  const Value& operator[](size_t i) const { return arr.at(i); }
  size_t size() const;
};

struct Value::Member {
  std::string first;
  Value second;
  Member(std::string k, Value v) : first(std::move(k)), second(std::move(v)) {}
};

inline size_t Value::size() const { return type == Type::kArray ? arr.size() : obj.size(); }
inline bool Value::has(const std::string& k) const {
  for (const auto& [key, v] : obj)
    if (key == k) return true;
  return false;
}
inline const Value& Value::operator[](const std::string& k) const {
  for (const auto& [key, v] : obj)
    if (key == k) return v;
  throw std::out_of_range("no key " + k);
}

class Parser {
 public:
  explicit Parser(const std::string& s) : s_(s) {}
  Value parse() {
    Value v = value();
    ws();
    if (p_ != s_.size()) fail("trailing characters");
    return v;
  }

 private:
  [[noreturn]] void fail(const std::string& m) { throw std::runtime_error("json: " + m + " at " + std::to_string(p_)); }
  void ws() {
    while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\n' || s_[p_] == '\t' || s_[p_] == '\r')) ++p_;
  }
  bool lit(const char* t) {
    const std::string x(t);
    if (s_.compare(p_, x.size(), x) == 0) {
      p_ += x.size();
      return true;
    }
    return false;
  }
  std::string string() {
    if (s_[p_] != '"') fail("expected string");
    ++p_;
    std::string out;
    while (p_ < s_.size() && s_[p_] != '"') {
      char c = s_[p_++];
      if (c == '\\') {
        const char e = s_[p_++];
        switch (e) {
          case 'n': out += '\n'; break;
          case 't': out += '\t'; break;
          case 'r': out += '\r'; break;
          case 'b': out += '\b'; break;
          case 'f': out += '\f'; break;
          case 'u': {
            const unsigned cp = unsigned(std::stoul(s_.substr(p_, 4), nullptr, 16));
            p_ += 4;
            if (cp < 0x80) out += char(cp);
            else if (cp < 0x800) out += char(0xC0 | (cp >> 6)), out += char(0x80 | (cp & 0x3F));
            else out += char(0xE0 | (cp >> 12)), out += char(0x80 | ((cp >> 6) & 0x3F)), out += char(0x80 | (cp & 0x3F));
            break;
          }
          default: out += e;
        }
      } else {
        out += c;
      }
    }
    if (p_ >= s_.size()) fail("unterminated string");
    ++p_;
    return out;
  }
  Value value() {
    ws();
    if (p_ >= s_.size()) fail("unexpected end");
    Value v;
    const char c = s_[p_];
    if (c == '{') {
      ++p_;
      v.type = Value::Type::kObject;
      ws();
      if (s_[p_] == '}') return ++p_, v;
      for (;;) {
        ws();
        std::string k = string();
        ws();
        if (s_[p_++] != ':') fail("expected ':'");
        v.obj.emplace_back(std::move(k), value());
        ws();
        if (s_[p_] == ',') {
          ++p_;
          continue;
        }
        if (s_[p_++] != '}') fail("expected '}'");
        return v;
      }
    }
    if (c == '[') {
      ++p_;
      v.type = Value::Type::kArray;
      ws();
      if (s_[p_] == ']') return ++p_, v;
      for (;;) {
        v.arr.push_back(value());
        ws();
        if (s_[p_] == ',') {
          ++p_;
          continue;
        }
        if (s_[p_++] != ']') fail("expected ']'");
        return v;
      }
    }
    if (c == '"') {
      v.type = Value::Type::kString;
      v.str = string();
      return v;
    }
    if (lit("true")) return v.type = Value::Type::kBool, v.b = true, v;
    if (lit("false")) return v.type = Value::Type::kBool, v;
    if (lit("null")) return v;
    char* end = nullptr;
    v.num = std::strtod(s_.c_str() + p_, &end);
    if (end == s_.c_str() + p_) fail("bad value");
    p_ = size_t(end - s_.c_str());
    v.type = Value::Type::kNumber;
    return v;
  }
  const std::string& s_;
  size_t p_ = 0;
};

inline Value parse(const std::string& s) { return Parser(s).parse(); }
inline std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot read " + path);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}
inline Value parse_file(const std::string& path) { return parse(read_file(path)); }

}  // namespace gs::test::json
