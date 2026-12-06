// JSON plumbing for src/spot: the vendored nlohmann/json (third_party/json, MIT) and the canonical writer.
#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace gs::spot {

using json = nlohmann::json;

std::string canonical(const json& j);  // schemas/README.md §3
std::string canonical_number(double v);

// RFC 6901 escaping of one reference token.
inline std::string pointer_token(const std::string& key) {
  std::string s;
  for (char c : key) {
    if (c == '~')
      s += "~0";
    else if (c == '/')
      s += "~1";
    else
      s += c;
  }
  return s;
}

}  // namespace gs::spot
