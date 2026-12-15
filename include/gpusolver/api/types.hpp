// gs::api value types: contract C1 v1 (docs/design/gui.md §3.3).
//
// This header, engine.hpp and poker.hpp are the ONLY headers Swift sees. Rules (gui.md §3.3):
//  * std headers only (and <swift/bridging> in engine.hpp); no engine, Eigen, OMPEval or Metal headers.
//  * Plain value structs with named vector specializations (Swift cannot spell std.vector<Float>).
//  * Per-hand arrays use the fixed 1326-combo order of combos.hpp, flat row-major, with a `present` mask.
//  * No field is named after a Swift keyword (where, in, func, ...).
//  * Additive changes only after v1: new fields at the end of a struct, new functions.
// Semantics of every NodeView field: docs/design/nodeview.md (C5). Paths: docs/design/node_paths.md (C4).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gs::api {

using FloatVec = std::vector<float>;
using DoubleVec = std::vector<double>;
using I32Vec = std::vector<int32_t>;
using I64Vec = std::vector<int64_t>;
using U8Vec = std::vector<uint8_t>;
using U16Vec = std::vector<uint16_t>;
using StringVec = std::vector<std::string>;
using U32Vec = std::vector<uint32_t>;  // PL2: K-card hand indices (colex, docs/design/plo.md §3.3)
using U64Vec = std::vector<uint64_t>;

inline constexpr int32_t kApiVersion = 1, kNumCombos = 1326, kNumClasses = 169;

enum class Code : int32_t {
  kOk,
  kInvalidArgument,
  kParseError,
  kOutOfMemory,
  kMetalUnavailable,
  kNotFound,
  kBusy,
  kStale,
  kCancelled,
  kUnsupported,
  kIo,
  kFormat,
  kInternal
};

struct Status {
  Code code = Code::kOk;
  std::string message;   // engine wording, e.g. RangeParseError's token message
  std::string location;  // JSON pointer into the spot ("/tree/sizes/flop/0/bet") or a path token
  bool ok() const noexcept { return code == Code::kOk; }
};

enum class Street : uint8_t { kPreflop, kFlop, kTurn, kRiver };  // preflop for the suite; HU adapter rejects it
enum class NodeKind : uint8_t { kDecision, kChance, kTerminalFold, kTerminalShowdown };
enum class ActionKind : uint8_t { kFold, kCheck, kCall, kBet, kRaise, kAllIn };
enum class SizeBucket : uint8_t { kNone, kSmall, kMedium, kLarge, kOverbet, kAllIn };

struct Action {
  ActionKind kind = ActionKind::kCheck;
  int32_t seat = 0;          // actor
  int64_t street_to = 0;     // street "bet-to" chips: a B/R/A token's amount (x chip_unit postflop)
  int64_t total_commit = 0;  // cumulative chips since the spot root (Pio node-id amount, node_paths.md)
  double pot_fraction = 0;   // bet: size / pot before; raise: raise-to / pot after calling. Drives colour
  SizeBucket bucket = SizeBucket::kNone;
  std::string token;      // canonical: "X", "C", "F", "B18", "R54", "A975"
  std::string pio_token;  // Pio form: "c", "f", "b18" (cumulative)
  std::string label;      // "Bet 18", "Raise to 54", "All-in 975"
};
using ActionVec = std::vector<Action>;

struct Seat {
  int32_t index = 0;
  std::string id;    // "BB"
  std::string role;  // "OOP"
};
using SeatVec = std::vector<Seat>;

struct Capabilities {
  bool exact_values = true, exploitability = true, node_locking = false, tree_editing = false,
       resumable = true, isomorphism = true, runouts = false, multiway = false, preflop = false;
  int32_t max_seats = 2;
  uint32_t save_modes = 0;  // bit (1 << SaveMode) per supported mode
  // MC0 (docs/design/mccfr.md §7, C1 addendum): the solution uses a card abstraction somewhere (postflop
  // buckets: combos in a bucket share a strategy; the "approximately abstracted" badge), and it is trained by sampling
  // (values and metrics are estimates; NodeView::values_estimated is always true).
  bool card_abstraction = false, sampled = false;
  // PL4b (plo.md §2.3, pl4.md §11.3): the game variants ("nlhe", "plo4", "plo5", "plo6") and betting limits
  // ("nl", "pl") an engine solves; a solution's capabilities name its own variant. The GUI offers an engine
  // for a spot when both of the spot's are listed; features stay enabled by capability, never by engine id.
  StringVec variants{"nlhe"};
  StringVec limits{"nl"};
  // PL6w (pl6.md §10.2): Solution::query_hands serves grouped hand tables (the PLO engines).
  bool hand_tables = false;
};
struct MetricDef {
  std::string id, label, unit;
  bool lower_is_better = true;
};
using MetricDefVec = std::vector<MetricDef>;
struct EngineInfo {
  std::string id, name, version;
  Capabilities caps;
  MetricDefVec metrics;
  std::string primary_metric;
  std::string options_schema_json;  // JSON Schema of EngineOptions::engine_json
};
using EngineInfoVec = std::vector<EngineInfo>;

enum class Performance : uint8_t { kBackground, kBalanced, kMax };
struct EngineOptions {  // generic part only (D37)
  std::string engine_id = "hu_postflop";
  int32_t threads = 0;  // 0 = profile default
  Performance perf = Performance::kBalanced;
  std::string engine_json;  // engine-specific, e.g. HU: {"backend":"hybrid","isomorphism":true}
};
struct Targets {
  double target_metric = 0.3;   // primary metric target (HU: exploitability, % of the starting pot)
  uint32_t max_iterations = 0;  // 0 = none
  double max_seconds = 0;       // 0 = none
  // v0.2 (E10, node locking; gui_contracts.md §4.13): -1 = stop on the primary metric; a seat s >= 0 (0 / 1
  // heads-up, < max_seats for an N-seat engine, MC18) = stop when that seat's best-response gain (metric
  // "gain_pct_seat<s>", % of the starting pot) reaches target_metric, e.g. the unlocked seat of a locked solve.
  // An engine (or a measurement) without that seat's gain stops on the primary metric.
  int32_t target_seat = -1;
};

struct StreetCount {
  Street street = Street::kFlop;
  int64_t decisions = 0, boards = 0;
};
using StreetCountVec = std::vector<StreetCount>;  // one entry per street present in the tree
struct Estimate {
  Status status;
  StreetCountVec streets;  // exact with isomorphism for the HU engine
  uint64_t bytes = 0, bytes_available = 0;
  bool fits_ram = false;
  double est_ms_per_iteration = 0;  // 0 = unknown
  StringVec warnings;               // human-readable, e.g. "hybrid disabled: exceeds GPU buffer"
  std::string details_json;         // engine-specific, e.g. HU: {"gpu_max_buffer":..., "fits_gpu":true}
};

// Calculation state machine (gui.md §2.3, D34: Build allocates; no kAllocating). Transitions: C8,
// docs/design/jobcore.md and src/session/job_state.hpp.
enum class JobState : uint8_t { kEmpty, kBuilding, kReady, kRunning, kStopping, kStopped, kFinished, kFailed, kClosed };
struct Metric {
  std::string id;
  double value = 0;
  uint32_t at_iteration = 0;
};
using MetricVec = std::vector<Metric>;
struct Progress {
  uint64_t seq = 0;
  JobState state = JobState::kEmpty;
  uint32_t iteration = 0;
  std::string phase;  // kBuilding: "tree" | "allocating"; kRunning: "warming GPU" or empty
  double elapsed_s = 0, ms_per_iteration = 0, eta_s = -1;
  MetricVec metrics;  // HU: exploitability_pct, exploitability_chips, ev_seat0/1, mes_seat0/1
  FloatVec trace_iteration, trace_seconds, trace_value;  // primary metric, for the sparkline
  uint32_t values_iteration = 0;                         // last value pass
  uint64_t memory_bytes = 0;
  std::string backend;
  int32_t threads = 0;
  Performance perf = Performance::kBalanced;
  std::string stop_reason;  // "accuracy reached" | "max iterations" | "user" | "memory pressure"
  Status error;             // when kFailed
  StringVec log;            // lines after the caller's log cursor (see Job::progress)
  uint64_t log_cursor = 0;  // pass back to the next progress() call
  // v0.2 (E2b, gui_contracts.md §4.12): automatic in-run value refresh counters (for G-QoS gate / diagnostics).
  uint32_t auto_value_passes = 0;    // automatic value passes completed in this build
  double auto_value_pass_s = 0;      // cumulative seconds spent in automatic value passes in this build
  double auto_value_pass_share = 0;  // share of enabled solve + auto-pass time in automatic passes [0, 1]
};

// ---- Node data ----
struct NodeHeader {  // cheap, no per-hand data
  std::string path;    // canonical display path ("-" = root), e.g. "X/B18/C/D8d"
  std::string pio_id;  // "r:0:c:b18:c:8d"
  NodeKind kind = NodeKind::kDecision;
  Street street = Street::kFlop;
  int32_t actor = -1;  // -1 for chance / terminal
  I32Vec board;        // card indices (cards.hpp) in DISPLAY suits
  int64_t pot = 0;
  I64Vec stacks, committed;  // per seat
  ActionVec actions;
  DoubleVec action_freq;  // range frequency per action (line view)
  int32_t taken = -1;     // in a line: index of the action taken on the path
  // v0.2 (W1 contract, E9 fills it; gui_contracts.md §4.3): probability of reaching this node from the spot
  // root under both seats' average strategies and the deal (card removal included), in [0, 1]; 1 at the
  // root. Filled for every header of a navigate() answer whose query asked kLineFreq; -1 = not computed.
  double line_freq = -1;
};
using NodeHeaderVec = std::vector<NodeHeader>;
struct LineResult {
  Status status;
  NodeHeaderVec nodes;  // root .. path inclusive
};

// Unscoped on purpose (bit flags); Swift uses Fields.kStrategy.rawValue (verified in review).
enum Fields : uint32_t {
  kStrategy = 1,
  kReach = 2,
  kValues = 4,
  kActionValues = 8,
  kEquity = 16,
  kMatchups = 32 /* v0.2 */,
  kCategories = 64 /* v0.2 */,
  kLineFreq = 128 /* v0.2 (W1 contract, E9): NodeHeader::line_freq on every header of the answer */
};
// ---- Node flags (UA1: docs/design/unified_app.md §3.2, gui_contracts.md §4.15) ----
// What happens at a flop root (a chance node that deals the flop inside a preflop-rooted tree). Stable values.
enum class PostflopState : uint8_t {
  kNone = 0,                // not a flop root: a decision, a terminal, or a turn / river deal
  kAvailable = 1,           // the root has a postflop tree in this solution and its card abstraction is loaded
  kMultiway = 2,            // three or more seats see the flop: the pot is paid at equity
  kNoPostflop = 3,          // heads-up, but this solution has no postflop tree here (preflop only, no matching
                            // tree.postflop entry, or no card abstraction chosen when it was solved)
  kAbstractionMissing = 4,  // the solution has a postflop tree here, but its gs.abs/1 file was not found
};
// Per-node availability; Solution-level Capabilities stay the upper bound (Solution::navigate / node clear a
// flag the capabilities rule out). The node's street is NodeHeader::street (a chance node: the street it ends;
// ChanceView::street is the one it starts).
struct NodeFlags {
  bool abstracted = false;  // card-abstracted play: strategies here are per card bucket (blueprint postflop; the
                            // "≈ abstracted" badge). Values are estimates whenever NodeView::values_estimated
  bool runouts = false;     // Solution::runouts serves one-card templates through this node (turn / river deals
                            // on its line or below it); never at preflop nodes or at the 3-card flop deal
  bool locks = false;       // a decision the job can lock (gs.locks/1, Job::apply_locks)
  bool tree_edit = false;   // a decision tree.edits can target
  bool postflop_available = false;              // == (postflop == PostflopState::kAvailable)
  PostflopState postflop = PostflopState::kNone;  // at flop roots: why the line does or does not go on
  std::string postflop_reason;  // English, for kMultiway "multiway: ends at equity", kNoPostflop "this solution
                                // has no postflop", kAbstractionMissing "abstraction missing"; else empty
  // MC14 (gui_contracts.md §4.15): at a postflop node of nlhe_mccfr (a blueprint's flop, turn or river, or a
  // standalone three-way spot), the number of seats that saw the flop in this pot: 2 or 3. 0 elsewhere (preflop
  // nodes, flop roots, the heads-up engine: always heads-up). A pot of 3 stays a pot of 3 after a postflop fold:
  // live_seats then holds two seats, but the folded hand's cards are dead, so heads-up hand math (live_seat_view,
  // runout reports, Compare Nodes, the range views' two-seat form) does not apply.
  int32_t pot_players = 0;
};

// The hand space of per-hand arrays (docs/design/plo.md §3.3, §6.2): which hands, how many, in which order. The
// default is hold'em's 1326 combos in combos.hpp order. PL2 fills it in HandRangeParse (poker.hpp); Solution and
// NodeView carry it for PLO and NLHE engines (PL6x).
struct HandSpace {
  std::string variant = "nlhe";  // gs.spot/2 game.variant
  int32_t cards = 2;             // K
  uint32_t count = 1326;         // C(52, K)
  std::string order = "combo";   // "combo" (hold'em engines) or "colex"
};

struct NodeQuery {
  std::string path;
  uint32_t fields = kStrategy | kReach;
  uint64_t epoch = 0;
  bool allow_stale_values = true;  // false: run a value pass first if stale (~1 iteration)
  bool with_line = true;           // navigate(): also return the line headers
};
struct NodeView {
  Status status;
  NodeHeader header;
  SeatVec seats;
  std::string resolved_path;  // solved instance (differs under isomorphism)
  uint32_t iteration = 0, values_iteration = 0;
  bool values_stale = false, values_estimated = false;
  U8Vec present;      // seats x 1326
  FloatVec reach;     // seats x 1326 (initial weight x own strategy along the path)
  FloatVec strategy;  // actions x 1326 (actor)
  FloatVec ev, equity, eqr;  // seats x 1326, empty unless requested
  FloatVec action_ev;        // actions x 1326 (actor)
  // MC19 (mccfr.md §7, gui_contracts.md §4.17): the standard errors of sampled values, in ev's unit; filled
  // with ev (kValues) and action_ev (kActionValues) when values_estimated and the engine measures them, else
  // empty (exact values, or an engine that does not). Same layout as ev / action_ev; 0 where a value is exact or
  // not present, +infinity where a present combo has no estimate (its class never reached the node in the
  // deals). live_seat_view() moves ev_se's rows with ev's. The UI shows "±se" with a value and marks values
  // whose se exceeds its threshold as uncertain.
  FloatVec ev_se;            // seats x 1326
  FloatVec action_ev_se;     // actions x 1326 (actor)
  FloatVec matchups;       // seats x 1326, opponent reach compatible with the hand ("real" freq)
  DoubleVec seat_combos, seat_ev, seat_equity, seat_eqr;                 // range level, per seat
  DoubleVec action_freq, action_freq_real, action_combos, action_ev_avg;  // range level, per action
  // kCategories (v0.2, E6): per combo at the node's board, the same for every seat; ids and bits are
  // CategoryDefs (category_defs() in poker.hpp, gui_contracts.md §4.2). A combo that conflicts with the board
  // has kNoCategory and no draw flags.
  U8Vec made_category;  // 1326: MadeCategory value
  U16Vec draw_flags;    // 1326: DrawFlag bits
  // MC10 (mccfr.md §7 C1 addendum): at a blueprint's postflop decision node, per combo the actor's card bucket
  // on the node's street (the abstraction's bucket; the strategy of a combo is its bucket's), 0xFFFF for combos
  // on the board. Empty elsewhere. Filled with kStrategy.
  U16Vec bucket;
  // UA1 (unified_app.md §3.2, gui_contracts.md §4.15): always filled when status is ok.
  NodeFlags flags;
  // The seats that play the hand from here on, in postflop order: at a flop root every seat still in the hand
  // (2 or more); at a postflop node exactly two, [OOP seat, IP seat] (seat indices into `seats`; the heads-up
  // engine: {0, 1} at every node). Empty at preflop decisions and terminals. At postflop nodes of an N-seat
  // solution the engine fills `matchups` (kMatchups), `equity` / `seat_equity` (kEquity) and the matchup-weighted
  // aggregates for these two seats only; folded seats' rows are 0. live_seat_view() (poker.hpp) turns such a
  // view into the two-seat form heads-up consumers expect.
  I32Vec live_seats;
  // UA4 (gui_contracts.md §4.21): at a postflop node of nlhe_mccfr (a blueprint's pot, a standalone three-way spot)
  // the seats that saw the flop in this pot, in postflop order (2 or 3, flags.pot_players of them), folded ones
  // included; live_seats is the part still in. Empty elsewhere (preflop nodes, the heads-up engines, the stubs).
  // In a pot of three the engine fills `matchups` (the joint weight of the other two seats' hands), `equity` /
  // `seat_equity` (the three-way showdown share), `eqr` / `seat_eqr` and `action_freq_real` for the live seats.
  I32Vec pot_seats;
  // PL6x (plo_ui.md §7.3): the hand space of this node's solution (NLHE default: 2-card 1326 combo order).
  HandSpace hand_space;
};

// TR1 (docs/design/trainer.md §7.1): single-hand strategy and optional EV query at one node (avoids pulling
// 1,326-wide NodeView arrays for a single combo).
struct HandRow {
  Status status;
  std::string path;
  int32_t combo = -1;
  int32_t actor = -1;
  bool present = false;
  float reach = 0.0f;
  ActionVec actions;
  FloatVec probs;
  float ev = 0.0f;
  float ev_se = 0.0f;
  bool has_ev = false;
  FloatVec action_ev;
  FloatVec action_ev_se;
  bool has_action_ev = false;
  bool values_estimated = false;
  int32_t bucket = -1;
};

struct NavResult {  // one worker round trip (D35)
  Status status;
  NodeHeaderVec line;
  NodeView node;
};
enum class CardState : uint8_t { kDealt, kIsomorphic, kDead };
struct CardOutcome {
  int32_t card = 0;
  CardState state = CardState::kDead;
  int32_t representative = -1;  // kIsomorphic: the solved card; kDealt: == card; kDead: -1
};
using CardOutcomeVec = std::vector<CardOutcome>;
struct ChanceView {
  Status status;
  std::string path;
  Street street = Street::kTurn;  // the street the card starts
  CardOutcomeVec cards;           // all 52 cards, in card-index order
  // MC0 (mccfr.md §7, C1 addendum): cards one D step deals here: 1 (turn, river) or 3 (a flop dealt inside a
  // preflop-rooted tree; its path step is "D" + 3 cards, e.g. DQsJh2h, node_paths.md §8).
  int32_t cards_per_deal = 1;
  // UA1 (gui_contracts.md §4.15): at a flop root, NodeFlags::postflop. Only kAvailable offers cards; otherwise
  // status is kNotFound (kMultiway, kNoPostflop) or kUnsupported (kAbstractionMissing) with the reason as its
  // message, every card is kDead, and postflop_reason is NodeFlags::postflop_reason. kNone at other deals.
  PostflopState postflop = PostflopState::kNone;
  std::string postflop_reason;
};

// ---- Runout reports (v0.2: W1 contract, E9 implements; gui_contracts.md §4.3, node_paths.md §4) ----
// One row per card of the chance node a template's `D*` step stands for, in card-index order (52 rows), plus
// a weighted average row. Fields: kStrategy -> action_freq; kValues -> seat_ev, action_ev_avg; kEquity ->
// seat_equity. card, state, representative, path, weight and seat_combos are always filled.
struct RunoutRow {
  int32_t card = 0;        // card index (display suits); -1 in RunoutReport::average
  bool available = false;  // false: dead (on the board or dealt earlier on the path); its vectors are empty
  DoubleVec action_freq, seat_ev, seat_equity;  // NodeView semantics at the row's target node
  // v0.2 additions (W1)
  CardState state = CardState::kDead;  // as ChanceView at the chance node
  int32_t representative = -1;         // as CardOutcome::representative
  std::string path;                    // the template with this card dealt (display suits); "" when dead
  double weight = 0;                   // probability of this card given both ranges at the chance node; the
                                       // available rows sum to 1 (average row: 1)
  double target_freq = 0;              // probability of reaching the target from the chance node given this
                                       // card (1 when the target is the node right after the deal)
  DoubleVec seat_combos;               // per seat: NodeView::seat_combos at the target
  DoubleVec action_ev_avg;             // per action of the target's actor: NodeView::action_ev_avg
};
using RunoutRowVec = std::vector<RunoutRow>;
struct RunoutQuery {
  std::string path_template;  // canonical path with exactly one "D*" step, e.g. "X/B18/C/D*/X"
  uint32_t fields = kStrategy;
  uint64_t epoch = 0;              // cancellation watermark, as NodeQuery::epoch
  bool allow_stale_values = true;  // as NodeQuery
};
struct RunoutReport {  // v0.2
  Status status;
  std::string template_path;
  ActionVec actions;  // the target's actions (the same under every card); empty unless it is a decision
  RunoutRowVec rows;  // 52, card-index order
  RunoutRow average;  // weighted over the available rows (gui_contracts.md §4.3)
  // v0.2 additions (W1)
  std::string chance_path;  // the chance node `D*` deals at (the template's prefix)
  Street street = Street::kTurn;  // the street the dealt card starts
  NodeKind target_kind = NodeKind::kDecision;
  int32_t actor = -1;  // the target's actor; -1 unless a decision
  SeatVec seats;
  uint32_t iteration = 0, values_iteration = 0;
  bool values_stale = false, values_estimated = false;
};

// ---- Bet-size provenance (v0.2, E8b; gui_contracts.md §4.11.1) ----
// Reports every config field, entered size expression, all-in rule, merge, and tree edit that produced a
// bet / raise / all-in action in a built tree.
enum class SizeSourceKind : uint8_t {
  kConfigBet,         // tree.sizes[street][seat].bet
  kConfigRaise,       // tree.sizes[street][seat].raise
  kConfigDonk,        // tree.sizes.donk[street]
  kAfterRaiseBet,     // tree.one_size_after_raise.bet
  kAfterRaiseRaise,   // tree.one_size_after_raise.raise
  kAddAllIn,          // tree.add_allin / per-seat add_allin
  kAddAllInSpr,       // tree.add_allin_spr
  kAllInThreshold,    // tree.allin_threshold_pct_stack promoted a size to all-in
  kForceAllInSpr,     // tree.force_allin_spr promoted a size to all-in
  kRaiseCapAllIn,     // tree.cap_mode "nl" converted the last allowed bet / raise to all-in
  kEditAddSize,       // tree.edits[edit_index] op "add_size" (preflop: a node edit's add_size)
  kEditReplaceSizes,  // tree.edits[edit_index] op "replace_sizes"
  // MC21a, preflop-rooted spots (docs/design/mc21.md §7.2; every action of a decision has sources, fold / check /
  // call included):
  kPreflopRule,  // tree.preflop[rule_index] (rule_index -1: the default, rule 3); also MC20a's capped raise sizes
  kPreflopCap,   // the cap (rule 1) and rule 7: fold, check, the all-in (under pot-limit the maximum)
  kEditSetMenu,  // tree.edits[edit_index] op "set_menu" at one node
  kEditPattern,  // tree.edits[edit_index], a pattern edit (`when`), any op
};
struct SizeSource {
  SizeSourceKind kind = SizeSourceKind::kConfigBet;
  Street street = Street::kFlop;
  int32_t seat = -1;            // 0 = OOP, 1 = IP, -1 = N/A
  std::string expr;             // expression as entered ("52", "e", "3x", "2.8x", ...); empty for rules
  bool merged = false;          // true if merged into this action from a smaller candidate amount
  int64_t original_amount = 0;  // street-to engine chips before merging / all-in promotion (0 if N/A)
  int32_t edit_index = -1;      // index into tree.edits (>= 0 for edits or raise_cap edit)
  bool clamped_min = false;     // true if raised to min_bet / min-raise
  // MC21a (preflop): kPreflopRule's rule (-1: the default); a raise above the pot-limit maximum played as it.
  int32_t rule_index = -1;
  bool clamped_max = false;
};
using SizeSourceVec = std::vector<SizeSource>;
struct ActionProvenance {
  SizeSourceVec sources;         // empty for fold / check / call
  double merging_threshold = 0;  // merging threshold in effect when any source has merged == true
};
using ActionProvenanceVec = std::vector<ActionProvenance>;

// ---- Tree outline (v0.2: W1 contract, E9 implements; for the tree editor, gui_contracts.md §4.4) ----
// Template paths: every chance step is written "D*" (one per chance node), so the outline never branches by
// card. Nodes in pre-order (children in action order).
struct OutlineNode {
  std::string path;  // template path, e.g. "X/B18/C/D*/X"
  NodeKind kind = NodeKind::kDecision;
  int32_t actor = -1;
  int64_t pot = 0;
  ActionVec actions;  // decisions only
  int32_t depth = 0;  // relative to TreeOutline::from_path (0 = that node)
  // v0.2 additions (W1)
  Street street = Street::kFlop;
  int32_t parent = -1;           // index into TreeOutline::nodes; -1 for the first node
  int32_t index_in_parent = -1;  // the parent's action index that leads here (0 below a chance node)
  int32_t child_count = 0;       // children in the full tree (more than listed when the depth cut them)
  I64Vec stacks, committed;      // per seat, NodeHeader semantics
  // v0.2 addition (E8b; gui_contracts.md §4.11.1): bet-size provenance parallel to `actions` (decisions
  // only); empty when provenance is unknown (e.g. a tree loaded from a file written before E8b, or a backend
  // without provenance).
  ActionProvenanceVec action_provenance;
  // MC21a (preflop-rooted spots: describe_tree / spot_outline; docs/design/mc21.md §7.2). Paths are C4 (flop roots
  // are kChance nodes with no child: postflop is not part of the preflop outline).
  std::string selector;    // the node's edit selector (node_paths.md §9), "BTN:R/SB:F"; empty for postflop nodes
  int32_t rule = -1;       // decisions: the tree.preflop index of the base menu; -2 the cap, -1 the default (rule 3)
  I32Vec edits;            // decisions: the tree.edits entries applied here (patterns, node menu ops, raise removes)
  ActionVec base_actions;  // decisions an edit changed: the actions of the rules alone (removed ones included)
  std::string pot_type;    // preflop flop roots: limped, srp, 3bp, 4bp, 5bp+
  // MC21b (preflop-rooted spots): the node's subtree in the whole tree (the node included; whatever `depth` cut),
  // so an editor can show what lies below each action from a depth-1 outline. 0 for postflop outlines.
  int64_t subtree_decisions = 0;
  int64_t subtree_flop_roots = 0;
};
using OutlineNodeVec = std::vector<OutlineNode>;
struct TreeOutline {  // template paths, no cards (v0.2)
  Status status;
  OutlineNodeVec nodes;
  // v0.2 additions (W1)
  std::string from_path;    // template form of the requested start
  int64_t total_nodes = 0;  // template nodes in the whole tree (cards not expanded)
  bool truncated = false;   // the answer stopped at kOutlineMaxNodes
};
inline constexpr int32_t kOutlineMaxNodes = 200000;

// ---- Preflop tree edit status (MC21a; docs/design/mc21.md §7.2) ----
struct PreflopEditStatus {
  int32_t index = 0;        // into tree.edits as given
  std::string status;       // "applied", "no_effect", "unmatched", "stale", "error"
  int32_t decisions = 0;    // decisions it applied at
  int32_t changed = 0;      // ... whose actions it changed
  std::string path, selector;  // the node its `at` names (node edits; anchored patterns: the anchor); empty else
  int32_t stale_step = -1;  // stale `at`: the 0-based step that does not resolve
  std::string message;      // the diagnostic's message (empty when applied)
};
using PreflopEditStatusVec = std::vector<PreflopEditStatus>;
// MC21b: a preflop decision that edits apply at (TreeDescription::edited), in tree (pre-order) order.
struct PreflopEditedNode {
  std::string path, selector;  // C4 path and edit selector
  int32_t actor = -1;
  int32_t rule = -1;           // the base menu's rule, as OutlineNode::rule
  I32Vec edits;                // the tree.edits entries applied here, as OutlineNode::edits
  bool changed = false;        // the actions differ from the rules alone (OutlineNode::base_actions filled)
};
using PreflopEditedNodeVec = std::vector<PreflopEditedNode>;

// ---- Tree description (v0.2, E8: gui.md §4; for the tree editor before/after edits) ----
// Summary of a spot's template tree (with tree.edits applied) without building a solver or arena:
// overall and per-street template node counts plus the pre-order TreeOutline from `from_path`.
struct TreeDescription {
  Status status;
  TreeOutline outline;          // pre-order template nodes from `from_path` up to `depth`
  StreetCountVec streets;       // template decision counts per street present in the tree (boards = 0: no layout)
  int64_t total_nodes = 0;      // template nodes in the whole tree
  int64_t decision_nodes = 0;
  int64_t chance_nodes = 0;
  int64_t fold_nodes = 0;
  int64_t showdown_nodes = 0;
  int32_t max_depth = 0;
  std::string spot_key;         // spot key version 3 (includes canonical tree.edits)
  std::string normalized_json;  // normalized gs.spot/2 JSON
  // MC21a: preflop-rooted spots (the rules tree, tree.edits applied; streets = one preflop entry, chance_nodes =
  // flop roots). When the tree builds but the spot has errors (stale or refused edits), status carries the first
  // error and everything else is still filled (the tree without those edits), so the editor can show them.
  bool preflop = false;
  PreflopEditStatusVec edits;      // per tree.edits entry
  I64Vec flop_roots_by_pot_type;   // limped, srp, 3bp, 4bp, 5bp+
  I64Vec allin_by_players;         // all-in terminals by live seats at the showdown (index 0 .. 10)
  // MC21b: every decision of the whole tree that edits apply at (whatever `from_path` and `depth`), pre-order; the
  // setup tab's "edited at N spots" marks and the editor's edit list read it without a full outline.
  PreflopEditedNodeVec edited;
};

// ---- Hand categories (v0.2: W1 contract; E6 classifies; gui_contracts.md §4.2) ----
// Made categories are exclusive (one per combo, NodeView::made_category); draw flags are bits
// (NodeView::draw_flags); draw classes are exclusive and derived from the flags (draw_class_of()). The values
// are stable: they are stored in files and the index, so an entry is never renumbered or reused, only added.
enum class MadeCategory : uint8_t {
  kNothing = 0, kKingHigh = 1, kAceHigh = 2, kLowPair = 3, kUnderpair = 4, kThirdPair = 5, kSecondPair = 6,
  kPocketBelowTopPair = 7, kTopPair = 8, kTopPairTopKicker = 9, kOverpair = 10, kTwoPair = 11, kTrips = 12,
  kSet = 13, kStraight = 14, kFlush = 15, kFullHouse = 16, kTopFullHouse = 17, kQuads = 18, kStraightFlush = 19
};
inline constexpr int32_t kNumMadeCategories = 20;
inline constexpr uint8_t kNoCategory = 255;  // a combo that conflicts with the board
enum DrawFlag : uint16_t {  // unscoped on purpose (bit flags), as Fields
  kDrawFlush = 1 << 0,              // flush_draw
  kDrawNutFlush = 1 << 1,           // nut_flush_draw (kDrawFlush is set too)
  kDrawBackdoorFlush = 1 << 2,      // backdoor_flush_draw (flop only)
  kDraw8OutStraight = 1 << 3,       // 8out_straight_draw (open-ended or double gutshot)
  kDraw4OutStraight = 1 << 4,       // 4out_straight_draw (gutshot)
  kDrawBackdoorStraight = 1 << 5,   // backdoor_straight_draw (flop only)
  kDrawOvercards = 1 << 6           // overcards (two hole cards above the board, no pair)
};
inline constexpr int32_t kNumDrawFlags = 7;
enum class DrawClass : uint8_t {
  kNoDraw = 0, kOvercards = 1, kBackdoor = 2, k4OutStraight = 3, k8OutStraight = 4, kFlushDraw = 5,
  kNutFlushDraw = 6, kComboDraw = 7
};
inline constexpr int32_t kNumDrawClasses = 8;
enum class CategoryKind : uint8_t { kMade, kDrawFlag, kDrawClass };
struct CategoryDef {
  int32_t id = 0;  // made / draw class: the stored value; draw flag: the bit index (flag = 1 << id)
  CategoryKind kind = CategoryKind::kMade;
  std::string key;    // stable machine name, never translated: "top_pair", "8out_straight_draw"
  std::string label;  // English display name: "Top pair", "Open-ended (8 outs)"
  std::string group;  // made: "high_card" | "pair" | "two_pair" | "three_of_a_kind" | "straight" | "flush" |
                      // "full_house" | "quads" | "straight_flush"; draws: "flush" | "straight" | "other"
  int32_t order = 0;  // display position within its kind, weakest first
  bool pio_name = false;  // the key is one of PioSOLVER's published category names (gui_presentation.md §7)
};
using CategoryDefVec = std::vector<CategoryDef>;
struct CategoryDefs {
  Status status;
  std::string scheme;  // "nlhe/1": the id table above; later schemes only add entries
  CategoryDefVec made, draw_flags, draw_classes;  // each sorted by id
};

// kPreflopOnly (MC6, gsol_format.md §8): an nlhe_preflop solution's strategy without postflop subtrees.
// kLean (TR4, trainer.md §7.4): strategy-only 8-bit quantized save (required sections + u8 strategies, no values).
enum class SaveMode : uint8_t { kFull, kStandard, kNoRivers, kNoTurns, kPreflopOnly, kLean };
struct SaveResult {
  Status status;
  std::string solution_id, file;
  uint64_t bytes = 0;
};

// ---- Library index (v0.2: W1 contract C11, E7b implements; gui_contracts.md §4.6) ----
struct ScanIssue {
  std::string file;  // the file that could not be indexed
  Status status;     // kIo, kFormat, kUnsupported, ...
};
using ScanIssueVec = std::vector<ScanIssue>;
struct StoreScan {  // result of Store::scan (and of add_file / rescan, through scan)
  Status status;              // not ok only when the scan itself failed (index unwritable, root missing)
  int32_t added = 0;          // files new to the index
  int32_t updated = 0;        // files whose size or mtime changed and were read again
  int32_t unchanged = 0;      // files skipped by (path, size, mtime)
  int32_t removed = 0;        // index rows whose file has gone (inside the scanned folder)
  int32_t failed = 0;         // == issues.size()
  StringVec solution_ids;     // of the added and updated files, in scan order
  ScanIssueVec issues;
};

// ---- Automatic in-run value refresh (v0.2: E2b; gui.md §3.6, gui_contracts.md §4.12) ----
// Configures periodic value passes during a running solve when a value view is visible. Disabled by default so
// headless / Strategy-view solves pay zero overhead.
struct ValueRefreshOptions {
  bool enabled = false;
  double min_interval_s = 10.0;          // refresh when the last pass is at least this old in solve time (0: off)
  double min_iteration_fraction = 0.10;  // refresh when iterations since last pass >= this fraction of it (0: off)
  double max_time_share = 0.10;          // maximum share of solve + refresh time spent in automatic passes [0, 1]
};

// ---- Node locking (v0.2: E10; gui_contracts.md §4.13) ----
// Job::check_locks / apply_locks take a gs.locks/1 document (JSON):
//   {"schema":"gs.locks/1", "isomorphism":"reject"|"apply_to_class",
//    "locks":[{"path":"X/B18/C/D8d/X", "all_runouts":false, "actions":["X","B30","A900"],
//              "strategy":[[1326 floats], ...one row per action...], "combos":[1326 x 0/1]}]}
// A lock with all_runouts locks every instance of the template node (each deal step reads as D*).
struct LockConflict {
  int32_t lock = -1;         // index into the document's "locks"
  std::string path;          // the lock's path as given
  std::string solved_path;   // the solved instance it would lock (canonical, solved suits)
  StringVec runouts;         // the other cards (display suits) that instance also stands for; empty for an
                             // all-runouts lock whose strategy differs between isomorphic runouts
  std::string reason;
};
using LockConflictVec = std::vector<LockConflict>;
struct LockError {
  int32_t lock = -1;  // index into the document's "locks" (-1 for a document-level error)
  Status status;      // error code, message and JSON pointer (e.g. "/locks/1/path")
};
using LockErrorVec = std::vector<LockError>;
struct LockResult {
  Status status;            // kInvalidArgument: a malformed document, or conflicts under "reject"
  int32_t locks = 0;        // lock entries in the document
  int64_t instances = 0;    // affected (node, board) instances
  int64_t rows = 0;         // locked (instance, hand) rows (lock: true)
  LockConflictVec conflicts;
  bool rebuild_offer = false;  // conflicts that a rebuild without isomorphism removes
  uint64_t bytes = 0;                      // the solve's arena now ...
  uint64_t bytes_without_isomorphism = 0;  // ... and after a rebuild without isomorphism (0 = not computed)
  bool applied = false;     // apply_locks: the locks are in effect (Go re-solves with them)
  LockErrorVec errors;      // every failing lock (in document order), each with its JSON pointer in status.location
  // v0.2 additions (E10b; gui_contracts.md §4.13)
  int64_t unlocked_rows = 0;  // (instance, hand) rows written once without locking (lock: false)
  DoubleVec max_symmetry_adjustment;  // per lock entry (same length as "locks" when errors is empty): largest
                                      // |symmetrized - input| normalized probability adjustment under isomorphism
};

// Strategy redistribution for the lock editor (Pio 2.0 sliders; E10): moves the selected combos' strategy
// towards target action frequencies, taking each step from the combos whose EV loss is smallest; combos whose
// loss is within mixing_threshold of the smallest move together, proportionally. Actions marked dont_touch keep
// every combo's frequency. Every vector is in 1326 order (strategy and action_ev action-major, k x 1326).
struct LockAdjust {
  FloatVec strategy;         // k x 1326, the current strategy (rows of combos in range sum to 1)
  FloatVec action_ev;        // k x 1326 per-action EVs (chips); empty = every move is proportional
  FloatVec weights;          // 1326 reach weights at the node (frequencies are weighted by them)
  U8Vec selected;            // 1326; empty = every combo with weight > 0
  FloatVec target;           // k target frequencies over the selection (normalized; dont_touch entries ignored)
  U8Vec dont_touch;          // k; empty = none
  double mixing_threshold = 0;  // chips
};
struct LockAdjustResult {
  Status status;
  FloatVec strategy;         // k x 1326, the adjusted strategy (unselected combos unchanged)
  FloatVec achieved;         // k action frequencies over the selection after the move
  // Weighted mean EV over the selection (chips; 0 without EVs), per move: what the moves to lower-EV actions
  // give up and what the moves to higher-EV actions win. Both >= 0; the net EV change is ev_gain - ev_loss.
  double ev_loss = 0;
  double ev_gain = 0;
};

// ---- MC11: the heads-up bridge from a blueprint to exact solves (gui_contracts.md §4.16; unified_app.md §3.5;
// preflop_scope.md §5.6) ----
// Solution::project: a heads-up flop root of a preflop-rooted solution, with its flop, becomes a gs.spot/2 heads-up
// flop spot the exact engine solves ("exact for the heads-up projection": folded players' cards are ignored, both
// seats play at the effective stack).
struct ProjectQuery {
  // "<preflop prefix>/D<flop>": the flop decision of a heads-up flop root (the flop's three cards in any order),
  // or any postflop node below it (projected_path then names it in the projected spot).
  std::string path;
  // Optional: a gs.spot/2 `tree` object (e.g. {"kind":"sizes",...}) for the projected spot instead of the root's
  // tree.postflop entry; needed at a heads-up root without one. "" = the blueprint's postflop tree.
  std::string tree_json;
};
struct Projection {
  Status status;
  std::string spot_json;          // the normalized gs.spot/2: seats [OOP, IP], start.street "flop"
  std::string spot_key;           // its key (version 3, suit-canonical)
  std::string derived_from_json;  // provenance.derived_from for a solve of spot_json (gsol_format.md §3.1)
  std::string root_path;          // the source's flop decision, "<prefix>/D<flop>" (canonical)
  std::string projected_path;     // the queried node in the projected spot's paths ("-" = its root)
  I32Vec seats;                   // [OOP, IP]: the source's seat numbers of the two live seats
  StringVec seat_ids;             // their ids ("BB", "BTN")
  int64_t pot = 0;                // starting pot of the projected spot (chip units; antes and dead money included)
  int64_t stack = 0;              // effective stack behind (chip units)
  DoubleVec combos;               // [OOP, IP]: weighted combos of each range on the board (the reach at the root)
  bool blueprint_tree = true;     // false when ProjectQuery::tree_json replaced the root's tree
};
// to_projected_path / to_blueprint_path (poker.hpp) and spot_suit_map.
struct PathTranslation {
  Status status;
  std::string path;
};
struct SuitMap {
  Status status;
  U8Vec map;  // 4 entries, suits c d h s = 0 1 2 3: map[suit in the first spot] = suit in the second
};

// Solution::evaluate_flop: the T1-T3 checks of preflop_scope.md §5.6 / §6 on one heads-up flop root of a blueprint:
// the exact solve of the projection against the blueprint's abstract postflop strategy lifted into the same game.
struct FlopEvalQuery {
  std::string path;               // the flop decision, as ProjectQuery::path
  double target_pct = 0.5;        // the exact solve stops at this exploitability (% of the starting pot) ...
  uint32_t max_iterations = 500;  // ... or after this many iterations
  int32_t threads = 0;            // 0 = all cores
  bool isomorphism = true;        // suit isomorphism in the exact engine (the card buckets must be suit-invariant)
  // T2: the best responder gets these bet sizes (pot percentages, the sizes syntax) on top of the blueprint's on
  // every street; the blueprint's responses to other sizes are translated (pseudo-harmonic mapping). "" = no T2.
  std::string t2_sizes = "25,50,100,150";
};
struct FlopEval {
  Status status;
  std::string report_json;  // gs.flop_eval/1 (gui_contracts.md §4.16)
  double exact_exploitability_pct = 0;
  double blueprint_exploitability_pct = 0;  // T1
};

// Solution::lbr (MC12a, docs/design/mc12a.md; preflop_scope.md §6 V7): a local best response (Lisý & Bowling 2017)
// against a heads-up preflop-rooted solution, played on sampled deals: a lower bound on its exploitability
// (gui_contracts.md §4.19).
struct LbrQuery {
  int64_t deals = 100000;        // deals sampled; each is played twice (the responder in either seat)
  uint64_t seed = 1;
  int32_t threads = 0;           // 0 = all cores
  double max_seconds = 0;        // 0 = no cap (the result is then the same bits for any thread count)
  std::string extra_sizes;       // the responder's extra bet sizes, pot percentages ("25,150"); "" = the solution's
  std::string preflop = "call";  // "call": check or call preflop (the paper's default); "lbr": the local rule too
                                 // (V7's headline with "calling_range"; ignored in a subgame)
  std::string equity = "range";  // a bet's called branch: "range" (the paper's) or "calling_range"
  std::string path;              // "": the whole game; a flop decision "<flop root>/D<flop>": that subgame only
  std::string tables_dir;        // preflop "lbr": the directory of hu_class.gseq ("" = the gs_equity cache)
  // MC12b (docs/design/mc12b.md §3; gui_contracts.md §4.19b): solutions of 3+ seats are measured by the multiway LBR,
  // which values actions on sampled opponent hands: `samples` tuples per decision, `boards` completions each
  // (samples >= 1, boards 1-4096, samples x boards <= 65536; else kInvalidArgument).
  int32_t samples = 256;
  int32_t boards = 16;
};
struct LbrReport {
  Status status;
  std::string report_json;  // gs.lbr/1 (gui_contracts.md §4.19, mc12a.md §2.4)
  double lbr_mbb = 0;       // the responder's mean winnings over both seats, mbb per hand (no rake: <= exploitability)
  double se_mbb = 0;        // its standard error
  int64_t deals = 0;
  double seconds = 0;
};

// Solution::head_to_head (MC12b, docs/design/mc12b.md §2; preflop_scope.md §6 V8; gui_contracts.md §4.19b): this
// solution (A) against another of the same spot and tree (B), A in one seat and B in every other, rotated over the
// hero seats with the same cards; AIVAT (Burch et al. 2018) removes most of the luck.
struct H2hQuery {
  int64_t deals = 100000;      // deals sampled; each is played once per hero seat
  uint64_t seed = 1;
  int32_t threads = 0;         // 0 = all cores
  double max_seconds = 0;      // 0 = no cap (the result is then the same bits for any thread count)
  int32_t preflop_boards = 64; // boards per deal for the preflop check-down values (1-4096; else kInvalidArgument)
  std::string hero_seats;      // the seats A plays in turn, seat ids or indexes, comma separated; "" = every seat
};
struct H2hReport {
  Status status;
  std::string report_json;     // gs.h2h/1 (gui_contracts.md §4.19b)
  double value_mbb = 0;        // A's mean winnings per hand (AIVAT), mbb
  double se_mbb = 0;
  double plain_mbb = 0;        // the same hands' plain Monte Carlo estimate
  double plain_se_mbb = 0;
  double variance_factor = 0;  // var(plain) / var(AIVAT)
  int64_t deals = 0;
  double seconds = 0;
};

}  // namespace gs::api
