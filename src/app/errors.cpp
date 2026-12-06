#include "app/errors.hpp"

#include <array>

namespace gs::app {

using gs::api::Code;

namespace {
constexpr std::array<std::string_view, 13> kNames = {
    "ok",       "invalid_argument", "parse_error", "out_of_memory", "metal_unavailable", "not_found", "busy",
    "stale",    "cancelled",        "unsupported", "io",            "format",            "internal"};
constexpr std::array<std::string_view, 13> kTitles = {
    "OK",    "Invalid argument", "Parse error", "Out of memory",  "Metal unavailable", "Not found", "Busy",
    "Stale", "Cancelled",        "Unsupported", "File I/O error", "Bad file format",   "Internal error"};
}  // namespace

std::string_view code_name(Code c) { return size_t(c) < kNames.size() ? kNames[size_t(c)] : "internal"; }

std::optional<Code> code_from_name(std::string_view name) {
  for (size_t i = 0; i < kNames.size(); ++i)
    if (kNames[i] == name) return Code(i);
  return std::nullopt;
}

std::string_view code_title(Code c) { return size_t(c) < kTitles.size() ? kTitles[size_t(c)] : "Internal error"; }

std::string describe(const gs::api::Status& s) {
  if (s.ok()) return {};
  std::string out;
  if (!s.location.empty()) {
    out = std::string(code_title(s.code)) + " at " + s.location;
    if (!s.message.empty()) out += ": " + s.message;
    return out;
  }
  return s.message.empty() ? std::string(code_title(s.code)) : s.message;
}

std::string AppError::text() const {
  if (status.ok()) return {};
  return action.empty() ? describe(status) : action + ": " + describe(status);
}

}  // namespace gs::app
