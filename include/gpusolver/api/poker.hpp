// gs::api poker services: contract C1 v1 (docs/design/gui.md §3.3).
// Stateless, cheap, callable from any thread; never blocks on a job. Every function is noexcept.
#pragma once

#include "gpusolver/api/types.hpp"

namespace gs::api {

struct RangeParse {
  Status status;
  FloatVec weights;  // 1326, combos.hpp order
  std::string normalized;
  double combos = 0;  // weighted combo count
};
RangeParse parse_range(const std::string& text) noexcept;   // Pio / postflop-solver syntax, ":w" weights
std::string format_range(const FloatVec& weights) noexcept;  // exact round trip (range.hpp to_string)

struct SizeParse {
  Status status;
  std::string normalized;  // engine syntax (tree_config.hpp)
  int32_t error_pos = -1;  // byte offset of the offending element, -1 when ok
};
SizeParse parse_sizes(const std::string& text, bool for_raise, bool pio_syntax) noexcept;

struct Diagnostic {
  int32_t severity = 2;  // 0 info, 1 warn, 2 error
  std::string pointer;   // JSON pointer into the spot (schemas/diagnostics.md)
  std::string message;
};
using DiagnosticVec = std::vector<Diagnostic>;
struct SpotCheck {
  Status status;
  DiagnosticVec diagnostics;
  std::string normalized_json, spot_key;
};
SpotCheck check_spot(const std::string& spot_json) noexcept;  // < 5 ms typical

I32Vec class_of_combo() noexcept;  // 1326 -> 0..168 (grid order: row-major over ranks A..2)
StringVec class_names() noexcept;  // "AA", "AKs", ..., "32o" (169, grid order)

// Path formats for convert_path (node_paths.md).
inline constexpr int32_t kPathCanonical = 0, kPathPio = 1;
std::string convert_path(const std::string& spot_json, const std::string& path, int32_t from_fmt, int32_t to_fmt,
                         Status& out) noexcept;  // canonical <-> Pio r:0:c:b30

struct Categories {
  Status status;
  StringVec made_names, draw_names;
  U8Vec made;
  U16Vec draws;
};
Categories classify_board(const I32Vec& board) noexcept;  // v0.2

}  // namespace gs::api
