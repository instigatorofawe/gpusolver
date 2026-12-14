// gs::spot: the gs.spot/2 parser, checker and HU adapter (E4; gs.spot/2 since MC0b), PioSOLVER size syntax and
// tree configuration text (E4 / E4b), estimate() and the HU engine registry entry. Internal to the engine (not
// part of C1): the facade (src/api) and the HU backend's build call it. Design and semantics:
// docs/design/spot_v2.md (the format), docs/design/spot_adapter.md (the HU adapter).
//
// Contracts implemented here: schemas/gs.spot.v2.json and gs.spotdoc.v2.json (C2), the diagnostic pointers of
// schemas/diagnostics.md and spot_v2.md §8, the canonical form of schemas/README.md §3, the normalization of
// spot_v2.md §7 and spot key version 3 (spot_key.hpp). gs.spot/1 is refused (CheckResult::legacy).
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"  // RakeRule (UA5)
#include "gpusolver/solver_omaha.hpp"  // OmahaMemory (PL4b)
#include "gpusolver/tree_config.hpp"
#include "gpusolver/tree_layout.hpp"
#include "gpusolver/variant.hpp"
#include "spot/multiway_tree.hpp"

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
  std::string text;  // trimmed expression as entered ("52", "e", "3x", "2.8x", ...) for provenance (E8b)
  bool max = false;  // kAllIn written "max" (PL3; plo.md §5.2): the same amount as "a", kept by normalization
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
// an error). Both syntaxes take the aliases `pot` (= 100%, normalized to "100%") and `max` (the largest legal
// amount: all-in under no-limit, the pot-limit maximum under pot-limit; kept as "max"). Empty / whitespace =
// no sizes.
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

// ---------------------------------------------------------------------------------------------------------
// The HU postflop spot (compiled form)
// ---------------------------------------------------------------------------------------------------------
struct HuSpot {
  // Engine players: 0 = OOP (acts first), 1 = IP. seat[p] = index into the spot's `seats` array, which
  // gs.spot/2 lists in postflop action order, so always {0, 1}.
  std::array<int, 2> seat{0, 1};
  std::array<std::string, 2> seat_id;
  TreeConfig tree;          // amounts in engine chips (display amount / chip_unit)
  std::vector<Card> board;  // display order of the spot (normalized: flop cards sorted)
  std::array<Range, 2> ranges;
  std::array<PrivateHands, 2> hands;  // private_hands(range, board)
  double chip_unit = 1, bb = 1;
  double pot = 0, effective_stack = 0;  // display units
  // seats[].committed per engine player (display units): chips put in before the spot root; when the spot
  // gives none, half the pot each (the same rule as the normalized form).
  std::array<double, 2> start_committed{};
  // Rake (decision 4) as given: percent of the pot and cap in display chips (nullopt = none). Compiled into
  // tree.rake_rate / tree.rake_cap (engine chips), which every HU backend applies (E15). UA5: with cap_tiers (by
  // players who saw the flop; by players dealt in is refused) rake_cap is the cap the tiers give two players.
  double rake_pct = 0;
  std::optional<double> rake_cap;
  // PL4b (pl4.md §11.3): game.variant. For a PLO variant (K-card hands) the seats' ranges are `plo_ranges`
  // (normalized PloRangeExpr text, per engine player) and `ranges` / `hands` stay empty; hu_postflop refuses
  // such a spot, hu_postflop_omaha solves it.
  Variant variant = Variant::kNlhe;
  std::array<std::string, 2> plo_ranges;
  // PL6x (plo.md §3.7): optional per-seat binary class weights (e.g. iso_f32_b64) instead of range text.
  struct RangeWeights {
    std::string encoding;
    std::string data;
    std::vector<float> iso_weights;  // decoded f32[classes] in Waugh RoundIndexer({K}) order
  };
  std::array<std::optional<RangeWeights>, 2> plo_range_weights;
};

// MC14: a postflop-rooted spot of three seats (docs/design/mc14.md §3), for nlhe_mccfr: the seats in postflop
// order (seat 0 acts first), each with its own stack (side pots are played), its range, and the N-seat tree.
struct MultiwaySpot {
  int players = 3;
  std::vector<std::string> seat_id;
  std::vector<Range> ranges;
  std::vector<double> stack, committed;  // display units: chips behind at the root; chips put in before it
  Street street = Street::kFlop;
  std::vector<Card> board;  // the flop sorted (normalized), then turn and river as given
  double chip_unit = 1, bb = 1, pot = 0;
  double rake_pct = 0;
  std::optional<double> rake_cap;  // display chips; nullopt = no cap; UA5: the cap_tiers' cap for `players` seats
  bool no_flop_no_drop = true;
  MultiwayConfig tree;  // engine chips (display / chip_unit)
};

// The message of the /schema error for a gs.spot/1 or gs.spotdoc/1 (no converter, no back-compat; user
// decision 2026-12-07, preflop_scope.md §9.1 #8).
inline constexpr const char* kLegacySpotMessage =
    "gs.spot/1 is no longer supported: this spot was made by an older version of iSolver; create it again";

struct CheckResult {
  api::DiagnosticVec diagnostics;  // pointers per schemas/diagnostics.md ("/spot" prefix for a gs.spotdoc/2)
  std::string normalized_json;     // set when there is no error
  std::string spot_key;            // version 3 (spot_key.hpp), set with normalized_json
  bool legacy = false;             // a gs.spot/1 or gs.spotdoc/1 (the /schema error): callers answer kFormat
  bool preflop_rooted = false;     // start.street "preflop": the rule layer's diagnostics and a /start/street
                                   // error (MCCFR engines solve these; MC6 routes them)
  std::optional<HuSpot> hu;     // set when there is no error
  // MC14: a postflop-rooted spot of three seats. check() reports it with the heads-up engine's /seats error and
  // sets `multiway`; check_multiway() checks it for nlhe_mccfr (and sets `mw` when there is no error).
  bool multiway = false;
  std::optional<MultiwaySpot> mw;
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
// Parses and checks a gs.spot/2 (or a gs.spotdoc/2 holding one), normalizes it and compiles the HU spot,
// including a counting pass of the tree builder (builder limits such as kMaxActions and the
// kMaxTemplateNodes budget are reported at /tree). Does not build the ActionTree.
CheckResult check(const std::string& json_text);
// MC6: a preflop-rooted spot (start.street "preflop", tree.kind "rules"), for the MCCFR engines. The rule
// layer's diagnostics (MC3's parser and compiler: spot_v2.md §8), range problems at /seats/<i>/range; without
// an error the normalized spot (spot_v2.md §7: every default explicit, `note`s dropped, raise sizes and `allow`
// in canonical form, ranges in the engine's compact form, a full range absent) and its version-3 key, the
// normalized spot hashed as is (no suit canonicalization: a preflop spot has no board). This answers mc0b.md's
// open question 1: check_spot computes it (it routes on the spot) through this one normalizer, which the
// library index and the gs.sol/2 writer of the MCCFR engines use too. Never throws for bad input.
// `legacy` and `preflop_rooted` are set as by check(); `hu` stays empty.
CheckResult check_preflop(const std::string& json_text);
// PL8 (docs/design/pl8.md §2.4): the normalizer of Omaha and pot-limit preflop spots. The normalized spot writes
// game.variant, game.limit for every spot but hold'em no-limit (plo.md §2.1), the `allow` all-in bit as "max" under
// pot-limit (pl3r.md §3.1) and Omaha ranges in the PLO grammar's normalized form (plo.md §4); hold'em no-limit spots
// normalize byte for byte as before. PL8's second slice (pl8.md §10.6 5) lifted check_preflop's two PL3r refusals
// (Omaha variants, pot-limit) once nlhe_mccfr solved them, so the two are now the same function; pushfold_exact
// refuses Omaha in its own build and estimate.
CheckResult check_preflop_variant(const std::string& json_text);
// MC10: the heads-up postflop spot of a blueprint's flop root (the projection of preflop_scope.md §5.6; spot_v2.md
// §5.6): seats [OOP, IP] = the root's two live seats in seat order (postflop action order), each with the
// effective stack behind (the smaller of the two: chips beyond it are never at risk) and `committed` = its
// blinds, bets and antes; `start` = the flop with `board` (3 cards, e.g. "QsJh2h") and the line's pot (antes
// and folded seats' chips included); `tree` = the matched tree.postflop entry's sizes tree as written; the
// spot's game (bb, sb, chip unit, rake); full ranges (kFullRangeText) unless `ranges` gives the two range texts. compile() of
// this text is the exact engine's TreeConfig for the root, which is what the blueprint's postflop subtree is
// built from, so the two trees are the same by construction (tested node for node, mc10.md). Throws
// std::invalid_argument when `root` is not a flop root with a postflop entry, or the spot is not normalized.
// MC11: a non-empty `tree_json` (a gs.spot/2 `tree` object, e.g. a "sizes" tree) replaces the entry's tree; any
// heads-up flop root then projects, with or without a tree.postflop entry.
std::string postflop_root_spot(const std::string& normalized_spot_json, const mccfr::rules::PreflopTree& tree,
                               int32_t root, const std::string& board,
                               const std::array<std::string, 2>* ranges = nullptr,
                               const std::string* tree_json = nullptr);
// MC14: the same for a root of two or three live seats: heads-up forwards to postflop_root_spot; three-way, the
// three live seats in seat order, each with its own chips behind (capped at the largest other stack: chips no one
// can match are never at risk), its commitment and the line's pot: a postflop-rooted spot of three seats whose
// compile_multiway() tree is the blueprint's three-way template. `ranges` (one per live seat) may be null.
// A non-empty `tree_json` (a gs.spot/2 `tree` object) replaces the entry's tree and allows projecting any 2-way or
// 3-way flop root even without a tree.postflop entry.
// Coarse by default: a three-way root whose entry has no `players` predicate plays kCoarseThreeWayTree (the
// entry's sizes are its heads-up roots'); only an entry with "players": 3 sets a three-way root's sizes.
std::string postflop_root_spot_n(const std::string& normalized_spot_json, const mccfr::rules::PreflopTree& tree,
                                 int32_t root, const std::string& board,
                                 const std::vector<std::string>* ranges = nullptr,
                                 const std::string* tree_json = nullptr);
// MC14: check() for a postflop-rooted spot of three seats (start.street flop, turn or river; tree.kind "sizes"):
// the game, seats (id, stack, committed, range: required), start, and the multiway sizes tree (spot_v2.md §6 with
// roles OOP / MID / IP or seat ids; a seat without an entry of its own takes IP's when it is the MID seat, else
// none; the heads-up-only options dont_3bet, force_flop, min_bet, one_size_after_raise and edits are refused unless
// at their defaults). Normalizes (every default explicit, ranges compact, flop sorted, sizes per seat id in engine
// syntax) and keys the spot (version 3 suit-canonical key over board and all 3 live ranges). Never throws.
CheckResult check_multiway(const std::string& json_text);
// check_multiway() that throws SpotError on the first error.
MultiwaySpot compile_multiway(const std::string& json_text);
// Every hand (1,326 combos), as a range text: the projection's default range.
extern const char* const kFullRangeText;
// MC14: the coarse three-way menu (preflop_scope.md §2.5, first row): one bet of 50% pot on every street, raises
// all-in only, MID plays IP's sizes. The sizes tree of a three-way flop root whose tree.postflop entry has no
// `players` predicate.
extern const char* const kCoarseThreeWayTree;
// The board postflop_root_spot uses when only the tree matters (its cards never change the betting tree).
inline constexpr const char* kTemplateBoard = "AsKd2c";

// check() that throws SpotError on the first error (for Build).
struct SpotError : std::invalid_argument {
  std::string pointer;
  SpotError(std::string ptr, const std::string& msg) : std::invalid_argument(msg), pointer(std::move(ptr)) {}
};
HuSpot compile(const std::string& json_text);  // a three-seat spot: SpotError at /seats (heads-up engine)

// UA5: the poker core's RakeRule of a checked spot's game.rake (its JSON text: pct, cap, no_flop_no_drop, cap_tiers;
// spot_v2.md §4), caps divided by `chip_unit` (1: the spot's chips as written). The MCCFR engines settle with it
// (RakeRule::cap_for picks a tier by players dealt in or who saw the flop). Throws std::invalid_argument for a
// rake the spot check would refuse.
RakeRule rake_rule(const std::string& rake_json, double chip_unit = 1);

// ---------------------------------------------------------------------------------------------------------
// HU engine registry entry, engine options and estimate()
// ---------------------------------------------------------------------------------------------------------
inline constexpr const char* kHuEngineId = "hu_postflop";
struct HuEngineOptions {
  std::string backend = "hybrid";  // "hybrid" | "cpu"
  bool backend_given = false;      // "backend" was in the options (else the automatic rule, auto_backend())
  bool isomorphism = true;
};
// Parses EngineOptions::engine_json (empty = defaults). Throws std::invalid_argument naming the bad member.
HuEngineOptions parse_engine_json(const std::string& engine_json);
api::EngineInfo hu_engine_info();
// PL4b: hu_postflop's error at /game/variant for a spot of another variant (its build and estimate).
std::string hu_variant_message(Variant v);
api::Estimate estimate(const std::string& spot_json, const api::EngineOptions& opts);
// Exact board counts per street {flop, turn, river} for a compiled spot (with or without isomorphism).
std::array<int64_t, kNumStreets> board_counts(const HuSpot& s, bool isomorphism);
// The same from the root board and the private hands (what HuBackend has before building a solver).
std::array<int64_t, kNumStreets> board_counts(Street initial, const std::vector<Card>& board,
                                              const std::array<PrivateHands, 2>& hands, bool isomorphism);
// Bytes of the CPU / hybrid engines' TreeLayout arena (CpuEngine layout options).
uint64_t arena_bytes(const HuSpot& s, bool isomorphism);
uint64_t arena_bytes(const ActionTree& tree, const std::vector<Card>& board,
                     const std::array<PrivateHands, 2>& hands, bool isomorphism);
uint64_t available_memory_bytes();  // platform::available_memory_bytes (gpusolver/platform.hpp)
// The CPU / hybrid engines' arena layout options (CpuEngine's).
LayoutOptions engine_layout(bool isomorphism);

// ---------------------------------------------------------------------------------------------------------
// PL4b: the exact K-card engine hu_postflop_omaha (src/spot/omaha_engine.cpp; docs/design/pl4.md §11)
// ---------------------------------------------------------------------------------------------------------
inline constexpr const char* kOmahaEngineId = "hu_postflop_omaha";
struct OmahaEngineOptions {
  bool memory_check = true;  // refuse a build whose estimate exceeds the available memory (§11.5)
  // "_test_available_bytes" (tests): the available memory the check assumes.
  uint64_t test_available_bytes = 0;
};
// Parses EngineOptions::engine_json (empty = defaults). Throws std::invalid_argument naming the bad member.
OmahaEngineOptions parse_omaha_engine_json(const std::string& engine_json);
api::EngineInfo omaha_engine_info();
// The engine's error at /game/variant for a hold'em spot.
std::string omaha_variant_message();
// Live hands (weight > 0, not touching the board) per engine player of a checked PLO spot, without building
// the hand sets. Throws SpotError at /seats/<i>/range when a seat has none (the range matches no hand, or
// none is left on the board). PLO6 full ranges take seconds (every hand is matched).
std::array<int, 2> omaha_hand_counts(const HuSpot& s);
// The hand sets (OmahaSolver's input) of a checked PLO spot; errors as omaha_hand_counts.
std::array<HandSet, 2> omaha_hand_sets(const HuSpot& s);
// Memory of a build (pl4.md §11.5): the solver's parts (OmahaSolver::estimate_memory; num_bins 0 = the bound)
// plus the inputs (hand sets and their construction, about 72 B per hand).
struct OmahaMemoryPlan {
  OmahaMemory solver;
  uint64_t inputs = 0;
  uint64_t total() const { return uint64_t(solver.total()) + inputs; }
};
OmahaMemoryPlan omaha_memory(const ActionTree& tree, Variant v, std::array<int, 2> num_hands, int threads,
                             uint32_t num_bins = 0);
// The available memory the build's check compares with (the option's test value, or the platform's).
uint64_t omaha_available_bytes(const OmahaEngineOptions& o);
// estimate() for kOmahaEngineId (registry.cpp routes on the engine id).
api::Estimate estimate_omaha(const std::string& spot_json, const api::EngineOptions& opts);
// PL5 (docs/design/pl5.md §2.3): one seat's hands counted per card and per card pair, so the hands that miss an
// instance board (the root board plus up to two dealt cards) count without a pass over the hands.
struct HandCardCounts {
  int64_t n = 0;
  std::array<int64_t, kNumCards> one{};
  std::vector<int64_t> two = std::vector<int64_t>(size_t(kNumCards) * kNumCards, 0);  // [a * 52 + b], a < b
  void add(CardMask hand);
  int64_t present(CardMask dealt) const;  // hands without a card of `dealt` (0, 1 or 2 cards)
};
// The raw strategy/<street> payload of a save (u16 values before zstd; gsol_format.md §4.4): every mode's total
// and the largest record. `root_board`: the spot's board (the tree's initial street).
struct OmahaSaveBytes {
  uint64_t standard = 0, no_rivers = 0, max_record = 0;
};
OmahaSaveBytes omaha_save_bytes(const ActionTree& tree, CardMask root_board,
                                const std::array<HandCardCounts, 2>& counts);
// The counts of a checked PLO spot's ranges (hands touching the board left out); errors as omaha_hand_counts.
std::array<HandCardCounts, 2> omaha_card_counts(const HuSpot& s);

// ---------------------------------------------------------------------------------------------------------
// The hybrid backend before anything is built: GPU limits, the device-memory prediction, the automatic
// backend choice (docs/design/eng_followups.md §1, §2)
// ---------------------------------------------------------------------------------------------------------
// What the build's GPU device offers the hybrid backend. Device-neutral; one implementation per device:
// src/spot/gpu_limits.mm (Metal), gpu_limits_cuda.cpp (CUDA), gpu_limits_none.cpp (no GPU backend).
struct GpuLimits {
  std::string device;  // the GPU's name; empty: no usable device (build without a GPU backend, or none found)
  bool resident = false;  // the hybrid keeps the offloaded boards in the device's own memory (CUDA, §5.2);
                          // false: unified memory, the arena itself is the GPU's buffer (Metal)
  uint64_t max_buffer_bytes = 0;  // unified: the arena must fit one GPU buffer (MTLDevice.maxBufferLength)
  // Resident: device memory a hybrid solve may use now (the free memory less the reserve, as CudaDevice
  // computes it at setup), and the device's total.
  uint64_t memory_available = 0, memory_total = 0;
  double default_fraction = 0;          // gpu_fraction the hybrid uses by default on this device
  int default_parts = 0;                // command buffers / streams per traversal by default
  uint64_t max_threadgroup_memory = 0;  // per threadgroup (block): the lane choice
  // Resident: persistent threadgroups per part the device uses by default for a kernel with `lanes` terminal
  // lanes and `concat_stride` (CUDA: one wave); 0 = unknown. Null when not applicable.
  int (*threadgroups)(int lanes, bool raked, uint32_t concat_stride) = nullptr;
  // The automatic backend rule's thresholds for this device (auto_backend(); measured, eng_followups.md §2):
  // the hybrid needs an arena of more than min_arena_per_cache x the CPU's last-level cache and at least
  // min_hands hands in the smaller range. 0 = no threshold.
  double min_arena_per_cache = 0;
  int min_hands = 0;
};
GpuLimits gpu_limits();
uint64_t gpu_max_buffer_bytes();  // gpu_limits().max_buffer_bytes (0 without a unified-memory GPU)
// estimate() against given limits (estimate(spot, opts) passes gpu_limits(); tests model other devices).
api::Estimate estimate(const std::string& spot_json, const api::EngineOptions& opts, const GpuLimits& gpu);

// Prediction of a resident device's share and memory for a spot (estimate(); docs/design/eng_followups.md
// §1). The model of HybridSolver's resident_bytes() (src/hybrid/hybrid_solver_impl.hpp) from the tree alone:
// per offloaded river board its regrets and cumulative strategies plus one item and output row per river
// subtree root; fixed: reach rows of every turn board, the parts' workspaces (an upper bound on the rows a
// subtree program needs) and the terminal tables (an upper bound). Boards are counted over all turns at once
// (the solver rounds per turn), so the fraction is approximate; the fixed part errs high.
struct HybridPlan {
  double fraction = 0;             // GPU share of the river boards that fits (<= the requested one)
  int64_t gpu_boards = 0;          // river boards on the GPU
  uint64_t device_bytes = 0;       // predicted device memory at `fraction`
  uint64_t host_pinned_bytes = 0;  // pinned host buffers (staging, output rows), part of the host memory
  uint64_t per_board_bytes = 0, fixed_bytes = 0;  // the model's terms
  bool fits = false;                              // at least one river board fits the budget
  bool limited_by_budget = false;                 // the budget lowered the share below the requested one
};
HybridPlan plan_resident_hybrid(const ActionTree& tree, std::array<int, 2> num_hands,
                                const std::array<int64_t, kNumStreets>& boards, const GpuLimits& gpu,
                                uint64_t budget_bytes, double requested_fraction);

// The automatic backend choice, for a hybrid request that did not name the backend (engine options without
// "backend"; HuBackend, estimate()). An explicit "backend" in the options is always respected. The hybrid
// does not pay off (measured, eng_followups.md §2) when
//   * the arena is small relative to the CPU's last-level cache: the CPU's river traversal runs from cache
//   and
//     the GPU's fixed costs per traversal (submission, transfers, completion) dominate (S2 turn, 10 MB:
//     hybrid 0.54x of cpu on the RTX 5070 box; Metal on the M4 Pro loses up to ~0.3 GB), or
//   * a range is narrow: a GPU threadgroup works on one board's hands, so with a few dozen hands most of its
//     threads idle (Metal: a 1.8 GB flop with 43 / 19 hands runs at 0.5x of cpu).
// Thresholds per device: GpuLimits::min_arena_per_cache and min_hands.
struct AutoBackend {
  bool hybrid = true;  // false: run cpu
  std::string reason;  // why cpu (for logs and the estimate's warnings); empty when hybrid
};
AutoBackend auto_backend(uint64_t arena_bytes, std::array<int, 2> num_hands, uint64_t cache_bytes,
                         const GpuLimits& gpu);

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
  std::string spot_json;           // gs.spot/2 (Pio syntax sizes); check() it for field diagnostics
  api::DiagnosticVec diagnostics;  // line = input line (1-based); pointer = the spot field it maps to
};
// `base_spot_json`: the spot whose seats, game and (with tree_only) ranges / board / pot / stacks are kept;
// empty = a default HU spot (seats "OOP" and "IP").
PioImport import_pio_config(const std::string& text, const std::string& base_spot_json, bool tree_only);

}  // namespace gs::spot
