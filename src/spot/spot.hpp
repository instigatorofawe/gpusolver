// gs::spot: the gs.spot/1 parser, checker and HU adapter (E4), PioSOLVER size syntax and tree configuration
// text (E4 / E4b), estimate() and the HU engine registry entry. Internal to the engine (not part of C1): the
// facade (src/api) and the HU backend's build call it. Design and semantics: docs/design/spot_adapter.md.
//
// Contracts implemented here: schemas/gs.spot.v1.json and gs.spotdoc.v1.json (C2), the diagnostic pointers of
// schemas/diagnostics.md, the canonical form and normalization of schemas/README.md §3-4, spot_key v1.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/tree_config.hpp"

namespace gs::spot {

// ---------------------------------------------------------------------------------------------------------
// Size expressions (gui.md §2.3, schemas/README.md §1)
// ---------------------------------------------------------------------------------------------------------
// One element of a size list as typed. `num` keeps the number as written so the normalized text never picks
// up binary noise (33 -> "33%", not "33.000000000000004%").
struct SizeExpr {
  BetSize::Kind kind = BetSize::Kind::kPotRelative;
  double num = 0;  // kPotRelative: percent; kPrevBetRelative: multiple; kConstant: chips (display units);
                   // kGeometric: cap in percent (0 = uncapped)
  int count = 0;   // kGeometric: streets (0 = street default); kConstant: per-size raise cap (0 = none)
};
struct SizeList {
  std::vector<SizeExpr> items;
  std::string error;       // empty when ok
  int32_t error_pos = -1;  // byte offset of the offending element in the input
  bool ok() const { return error.empty(); }
};
// Parses a comma-separated list. Pio syntax (pio = true): a bare number is % of the pot, `Nc` chips, `Nx` a
// raise to N times the bet faced (N >= 2, the minimum legal raise), `e` / `Ne` geometric, `a` all-in; the
// engine forms (`N%`, `NcMr`, `[N]eM%`) are accepted too. Engine syntax: tree_config.hpp (a bare number is
// an error). Empty / whitespace = no sizes.
SizeList parse_size_list(std::string_view text, bool for_raise, bool pio);
// Engine syntax text of a list ("33%, 3x, e, a"); constants in display units.
std::string engine_text(const std::vector<SizeExpr>& items);
// Pio syntax text ("33, 3x, e, a"). Elements Pio cannot express (`eM%`, `NcMr`) are left out and listed in
// `dropped` (engine text of each).
std::string pio_text(const std::vector<SizeExpr>& items, std::vector<std::string>* dropped = nullptr);
// Engine BetSizes; constants divided by chip_unit (throws std::invalid_argument when not a whole number of
// chip units).
std::vector<BetSize> to_bet_sizes(const std::vector<SizeExpr>& items, double chip_unit);

// ---------------------------------------------------------------------------------------------------------
// Canonical JSON (schemas/README.md §3) and spot keys (§4)
// ---------------------------------------------------------------------------------------------------------
// Canonical text of any JSON text (throws std::invalid_argument when not JSON).
std::string canonicalize(const std::string& json_text);
std::string sha256_hex(const std::string& bytes);
// "1:" + the first 32 hex digits of SHA-256(normalized_json).
std::string spot_key_v1(const std::string& normalized_json);
inline constexpr int kSpotKeyVersion = 1;

// ---------------------------------------------------------------------------------------------------------
// The HU postflop spot (compiled form)
// ---------------------------------------------------------------------------------------------------------
struct HuSpot {
  // Engine players: 0 = OOP (acts first), 1 = IP. seat[p] = index into the spot's `players` array.
  std::array<int, 2> seat{0, 1};
  std::array<std::string, 2> seat_id;
  TreeConfig tree;          // amounts in engine chips (display amount / chip_unit)
  std::vector<Card> board;  // display order of the spot (normalized: flop cards sorted)
  std::array<Range, 2> ranges;
  std::array<PrivateHands, 2> hands;  // private_hands(range, board)
  double chip_unit = 1, bb = 1;
  double pot = 0, effective_stack = 0;  // display units
  // start.committed per engine player (display units): chips put in before the spot root; when the spot
  // gives none, half the pot each (the same rule as the normalized form).
  std::array<double, 2> start_committed{};
  // Rake (decision 4) as given: percent of the pot and cap in display chips (nullopt = none). Compiled into
  // tree.rake_rate / tree.rake_cap (engine chips), which every HU backend applies (E15).
  double rake_pct = 0;
  std::optional<double> rake_cap;
};

struct CheckResult {
  api::DiagnosticVec diagnostics;  // pointers per schemas/diagnostics.md ("/spot" prefix for a gs.spotdoc/1)
  std::string normalized_json;     // set when there is no error
  std::string spot_key;
  std::optional<HuSpot> hu;     // set when there is no error
  int64_t template_nodes = 0;   // ActionTree size, when counted (no error before the tree check)
  bool tree_too_large = false;  // the /tree error "tree too large" (more than kMaxTemplateNodes)
  bool ok() const;              // no diagnostic of severity 2
  const api::Diagnostic* first_error() const;
};
// Upper bound on the betting tree (template nodes) a spot may have. Typical trees have a few thousand nodes
// (the PLAN §3a large tree: 3,231); a tree near this bound needs terabytes of arena on a flop or turn spot.
// check() counts nodes without storing them and stops here, so an oversized grid is rejected in
// milliseconds instead of being built (docs/design/spot_adapter.md §3).
inline constexpr int64_t kMaxTemplateNodes = 1'000'000;
// Parses and checks a gs.spot/1 (or a gs.spotdoc/1 holding one), normalizes it and compiles the HU spot,
// including a counting pass of the tree builder (builder limits such as kMaxActions and the
// kMaxTemplateNodes budget are reported at /tree). Does not build the ActionTree.
CheckResult check(const std::string& json_text);
// check() that throws SpotError on the first error (for Build).
struct SpotError : std::invalid_argument {
  std::string pointer;
  SpotError(std::string ptr, const std::string& msg) : std::invalid_argument(msg), pointer(std::move(ptr)) {}
};
HuSpot compile(const std::string& json_text);

// ---------------------------------------------------------------------------------------------------------
// HU engine registry entry, engine options and estimate()
// ---------------------------------------------------------------------------------------------------------
inline constexpr const char* kHuEngineId = "hu_postflop";
struct HuEngineOptions {
  std::string backend = "hybrid";  // "hybrid" | "cpu"
  bool isomorphism = true;
};
// Parses EngineOptions::engine_json (empty = defaults). Throws std::invalid_argument naming the bad member.
HuEngineOptions parse_engine_json(const std::string& engine_json);
api::EngineInfo hu_engine_info();
api::Estimate estimate(const std::string& spot_json, const api::EngineOptions& opts);
// Exact board counts per street {flop, turn, river} for a compiled spot (with or without isomorphism).
std::array<int64_t, kNumStreets> board_counts(const HuSpot& s, bool isomorphism);
// Bytes of the CPU / hybrid engines' TreeLayout arena (CpuEngine layout options).
uint64_t arena_bytes(const HuSpot& s, bool isomorphism);
uint64_t available_memory_bytes();  // platform::available_memory_bytes (gpusolver/platform.hpp)
uint64_t gpu_max_buffer_bytes();    // largest GPU buffer: MTLDevice.maxBufferLength; 0 without a GPU backend

// ---------------------------------------------------------------------------------------------------------
// PioSOLVER tree configuration text (decision 3; format: docs/design/spot_adapter.md §6)
// ---------------------------------------------------------------------------------------------------------
struct PioExport {
  api::Status status;
  std::string text;
  api::DiagnosticVec diagnostics;  // pointer = spot field, line = output line (1-based) or 0
};
PioExport export_pio_config(const std::string& spot_json);
struct PioImport {
  api::Status status;
  std::string spot_json;           // gs.spot/1 (Pio syntax sizes); check() it for field diagnostics
  api::DiagnosticVec diagnostics;  // line = input line (1-based); pointer = the spot field it maps to
};
// `base_spot_json`: the spot whose seats, game and (with tree_only) ranges / board / pot / stacks are kept;
// empty = a default HU spot (seats "OOP" and "IP").
PioImport import_pio_config(const std::string& text, const std::string& base_spot_json, bool tree_only);

}  // namespace gs::spot
