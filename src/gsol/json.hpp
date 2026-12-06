// Minimal JSON DOM, strict parser and canonical writer (schemas/README.md §3) for the gs.sol/1 reader and
// writer (E7a) and the interim spot compiler. Not a general-purpose library: numbers are binary64, objects keep
// their members in input order (canonical output sorts them), duplicate keys are rejected.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gs::solfile::json {

class ParseError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

class Value {
 public:
  enum class Type : uint8_t { kNull, kBool, kNumber, kString, kArray, kObject };
  using Array = std::vector<Value>;
  using Object = std::vector<std::pair<std::string, Value>>;

  Value() = default;
  static Value null() { return Value(); }
  static Value boolean(bool b);
  static Value number(double d);
  static Value string(std::string s);
  static Value array(Array a = {});
  static Value object(Object o = {});

  Type type() const { return type_; }
  bool is_null() const { return type_ == Type::kNull; }
  bool is_bool() const { return type_ == Type::kBool; }
  bool is_number() const { return type_ == Type::kNumber; }
  bool is_string() const { return type_ == Type::kString; }
  bool is_array() const { return type_ == Type::kArray; }
  bool is_object() const { return type_ == Type::kObject; }

  // Typed access; throw std::invalid_argument naming `what` on a type mismatch.
  bool as_bool(std::string_view what = "value") const;
  double as_number(std::string_view what = "value") const;
  int64_t as_int(std::string_view what = "value") const;  // integral numbers only
  const std::string& as_string(std::string_view what = "value") const;
  const Array& as_array(std::string_view what = "value") const;
  const Object& as_object(std::string_view what = "value") const;
  Array& mutable_array();
  Object& mutable_object();

  // Object member lookup (nullptr when absent or not an object). A member whose value is null counts as present.
  const Value* find(std::string_view key) const;
  // Member or a shared null value.
  const Value& operator[](std::string_view key) const;
  // Sets (replaces) an object member.
  void set(std::string key, Value v);

 private:
  Type type_ = Type::kNull;
  bool b_ = false;
  double n_ = 0;
  std::string s_;
  std::shared_ptr<Array> a_;
  std::shared_ptr<Object> o_;
};

// Strict RFC 8259 parse of one value (whitespace around it allowed). Throws ParseError with a byte offset.
Value parse(std::string_view text);

// Canonical form: sorted keys (code point order = byte order of UTF-8), null members dropped, no whitespace,
// strings escaping only ", \ and control characters, integral numbers below 2^53 as integers, others shortest
// round-trip.
std::string canonical(const Value& v);
std::string canonical_number(double d);
std::string quote(std::string_view s);  // canonical string literal

}  // namespace gs::solfile::json
