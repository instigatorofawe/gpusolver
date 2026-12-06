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
  int32_t line = 0;      // Pio tree configuration text: 1-based line it refers to; 0 = none (E4 addition)
};
using DiagnosticVec = std::vector<Diagnostic>;
struct SpotCheck {
  Status status;
  DiagnosticVec diagnostics;
  std::string normalized_json, spot_key;
};
SpotCheck check_spot(const std::string& spot_json) noexcept;  // < 5 ms typical

// PioSOLVER tree configuration text (Tree > Copy Config / Paste Config; decision 3, E4 addition to C1).
// Format and mapping: docs/design/spot_adapter.md §6. Nothing is dropped silently: every line that cannot
// be mapped (import) and every spot field Pio cannot express (export) is a Diagnostic with its `line`.
struct PioConfigText {
  Status status;
  std::string text;
  DiagnosticVec diagnostics;
};
PioConfigText export_pio_config(const std::string& spot_json) noexcept;
struct PioConfigImport {
  Status status;
  std::string spot_json;  // gs.spot/1: `base_spot_json` with the configuration applied
  DiagnosticVec diagnostics;
};
// tree_only: keep the base spot's ranges, board, pot and stacks (Pio's "change only betting structure").
PioConfigImport import_pio_config(const std::string& text, const std::string& base_spot_json,
                                  bool tree_only) noexcept;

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
