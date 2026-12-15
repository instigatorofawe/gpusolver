// gs::api trainer / practice facade: TR1 + TR3 (docs/design/trainer.md §7.1, §7.3; docs/design/tr1_tr3.md).
//
// Rules match engine.hpp / types.hpp:
//  * std headers + gpusolver/api headers only (no engine, Eigen, OMPEval, Metal, SQLite or JSON headers).
//  * Every function and method is noexcept.
//  * PracticeTable is ref-counted with global retain/release functions (same pattern as Job / Solution / Store).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::api {
class PracticeTable;
class TrainerStore;
class FlopSetJob;
}  // namespace gs::api

void gs_api_practice_retain(gs::api::PracticeTable*) noexcept;
void gs_api_practice_release(gs::api::PracticeTable*) noexcept;
void gs_api_trainer_store_retain(gs::api::TrainerStore*) noexcept;
void gs_api_trainer_store_release(gs::api::TrainerStore*) noexcept;
void gs_api_flopset_retain(gs::api::FlopSetJob*) noexcept;
void gs_api_flopset_release(gs::api::FlopSetJob*) noexcept;

namespace gs::api {

enum class PracticeMode : int32_t {
  kPostflopDrill = 0,  // deal at a postflop root (or across a flop set); ends on the river or earlier
  kPreflopDrill = 1,   // deal at preflop root or chosen preflop start_path; settles at flop roots
  kEndToEnd = 2,       // preflop through river; switches to exact/3-way/blueprint postflop at flop roots
};

enum class SeatRotation : int32_t {
  kFixed = 0,
  kRotating = 1,
};

enum class FlopDrawMode : int32_t {
  kNatural = 0,  // natural isomorphic flop weights renormalised over the flops present
  kUniform = 1,  // uniform over the flops present
};

enum class SourceKind : int32_t {
  kPreflop = 0,
  kPushfold = 1,
  kBlueprintPostflop = 2,
  kExactHu = 3,
  kExactMw3 = 4,
  kAbstractMw3 = 5,
  kEquitySettlement = 6,
};

struct PracticeOptions {
  PracticeMode mode = PracticeMode::kPreflopDrill;
  std::string start_path = "-";  // "-" for root, or a preflop node path for a spot drill
  SeatRotation rotation = SeatRotation::kFixed;
  int32_t hero_seat = 0;  // initial seat index in postflop action order (0..num_seats-1)
  uint64_t seed = 1;
  FlopDrawMode flop_draw = FlopDrawMode::kNatural;
  bool allow_blueprint_fallback = true;  // decision 2: fall back to blueprint postflop if no exact solve
  bool score_aivat = true;
  bool score_ev_loss = true;
  int32_t aivat_samples = 64;  // board samples for preflop / sampled chance expectations
};

struct PracticeAction {
  int32_t index = 0;
  Action action;
  std::string step;  // canonical path token (e.g. "F", "X", "C", "B50", "R250", "A10000")
};
using PracticeActionVec = std::vector<PracticeAction>;

struct PracticeState {
  Status status;
  uint64_t hand_index = 0;
  uint64_t hand_seed = 0;
  int32_t num_seats = 0;
  int32_t hero_seat = 0;
  int32_t button_seat = 0;
  StringVec seat_ids;
  I64Vec stacks;            // chips behind per seat
  I64Vec committed;         // total committed this hand per seat (excluding antes)
  I64Vec street_committed;  // committed on current street per seat
  I64Vec dead;              // antes per seat
  int64_t pot = 0;
  int64_t bb = 0;
  I32Vec board;             // 0, 3, 4 or 5 card indices (0..51)
  I32Vec hole_combos;       // combo index (0..1325) per seat
  U8Vec folded;             // 0/1 per seat
  U8Vec all_in;             // 0/1 per seat
  int32_t street = 0;       // 0=preflop, 1=flop, 2=turn, 3=river
  int32_t actor = -1;       // active seat, or -1 when hand_over
  bool hand_over = false;
  bool hero_to_act = false;
  std::string path;                 // canonical path of the hand
  std::string active_source_label;  // "exact", "blueprint", "preflop", "pushfold", "3-way, exact", "3-way, abstracted"
  SourceKind active_source = SourceKind::kPreflop;
  PracticeActionVec legal;
};

struct PracticeDecision {
  int32_t street = 0;
  int32_t seat = 0;
  bool is_hero = false;
  std::string path;
  std::string source_label;
  SourceKind source_kind = SourceKind::kPreflop;
  int32_t chosen_index = 0;
  Action chosen_action;
  ActionVec actions;
  FloatVec probs;  // solver's mixed strategy for this seat's combo
  double ev_strategy = 0.0;
  double ev_chosen = 0.0;
  double ev_loss = 0.0;  // ev_strategy - ev_chosen (chips)
  double ev_se = 0.0;
  bool has_ev_loss = false;
  bool values_estimated = false;
};
using PracticeDecisionVec = std::vector<PracticeDecision>;

struct PracticeHandScore {
  double actual_chips = 0.0;
  double actual_bb = 0.0;
  double allin_adj_chips = 0.0;
  double allin_adj_bb = 0.0;
  bool was_allin_before_river = false;
  double aivat_chips = 0.0;
  double aivat_bb = 0.0;
  double aivat_correction_chips = 0.0;  // aivat_chips = actual_chips - aivat_correction_chips
  bool has_aivat = false;
  bool aivat_estimated = false;
  double total_ev_loss_chips = 0.0;
  double total_ev_loss_bb = 0.0;
  bool has_ev_loss = false;
};

struct PracticeHandRecord {
  Status status;
  uint64_t hand_index = 0;
  uint64_t seed = 0;
  PracticeMode mode = PracticeMode::kPreflopDrill;
  std::string start_path;
  int32_t num_seats = 0;
  int32_t hero_seat = 0;
  StringVec seat_ids;
  I64Vec starting_stacks;
  I64Vec blinds_and_antes;
  int64_t bb = 0;
  double rake_paid = 0.0;
  I32Vec hole_combos;
  I32Vec board;
  PracticeDecisionVec decisions;
  std::string settlement_kind;  // "fold" | "showdown" | "equity" | "blueprint_leaf"
  std::string pot_type;         // "unopened" | "limped" | "srp" | "3bp" | "4bp" | "5bp+" | "multiway"
  DoubleVec net_chips;          // net chips per seat
  PracticeHandScore score;
};
using PracticeHandRecordVec = std::vector<PracticeHandRecord>;

struct MetricSummary {
  double mean_bb100 = 0.0;
  double ci95_bb100 = 0.0;  // 1.96 * SE in bb/100
  double total_bb = 0.0;
  double variance_bb2 = 0.0;
};

struct BreakdownRow {
  std::string key;
  uint64_t hands = 0;
  MetricSummary actual;
  MetricSummary allin_adj;
  MetricSummary aivat;
  double ev_loss_bb100 = 0.0;
};
using BreakdownRowVec = std::vector<BreakdownRow>;

struct PracticeSessionStats {
  uint64_t hands = 0;
  MetricSummary actual;
  MetricSummary allin_adj;
  MetricSummary aivat;
  double aivat_variance_factor = 1.0;  // var(actual) / var(aivat)
  double ev_loss_bb100 = 0.0;
  double total_ev_loss_bb = 0.0;
  bool aivat_estimated = false;
  BreakdownRowVec by_seat;
  BreakdownRowVec by_pot_type;
  BreakdownRowVec by_street;
  BreakdownRowVec by_source;
};

using SolutionPtrVec = std::vector<Solution*>;

// Opens a practice table over `primary` (and optional `postflop_solutions` for postflop flop-set drills or
// end-to-end exact/3-way flop overrides). Retains all provided Solutions for the table's lifetime.
PracticeTable* practice_open(Solution* primary, const SolutionPtrVec& postflop_solutions,
                             const PracticeOptions& opts, Status& out) noexcept SWIFT_RETURNS_RETAINED;
PracticeTable* practice_open(Solution* primary, const PracticeOptions& opts, Status& out) noexcept
    SWIFT_RETURNS_RETAINED;
// TR2 (docs/design/trainer.md §7.2): opens a practice table directly from solution file paths using the lean
// strategy-only reader (no solver arena) for hu_postflop / mw3_postflop / nlhe_postflop3 files and a
// background prefetching loader for multi-flop sets.
PracticeTable* practice_open_files(const std::string& primary_file, const StringVec& postflop_files,
                                   const PracticeOptions& opts, Status& out) noexcept SWIFT_RETURNS_RETAINED;

class SWIFT_SHARED_REFERENCE(gs_api_practice_retain, gs_api_practice_release) SWIFT_UNCHECKED_SENDABLE
    PracticeTable {
 public:
  // Deal the next hand (advancing hero seat if rotating) and step bots until hero_to_act or hand_over.
  PracticeState deal() noexcept;
  // Deal a specific hand deterministically from `hand_seed` (for replay / debugging).
  PracticeState deal_seed(uint64_t hand_seed) noexcept;
  // Current table state snapshot.
  PracticeState state() const noexcept;
  // Hero chooses `action_index` into state().legal. Advances only hero's action (call bot_step() or
  // step_to_hero() for bots).
  PracticeState act(int32_t action_index) noexcept;
  // Advance a single bot decision or chance deal.
  PracticeState bot_step() noexcept;
  // Advance all bot decisions and chance deals until hero_to_act or hand_over.
  PracticeState step_to_hero() noexcept;
  // Most recent decision (useful for Practice-mode immediate feedback after act()).
  PracticeDecision last_decision() const noexcept;
  // Solver's strategy row (and optional EV/action EV) for hero's current decision (handles suit-mapped
  // projected postflop and multi-flop drills transparently; kInvalidArgument if !hero_to_act).
  HandRow hero_row(bool want_values) const noexcept;
  // Complete hand record and TR3 scores for the finished hand (kInvalidArgument if hand not over).
  PracticeHandRecord record() const noexcept;
  // Running TR3 session statistics and breakdowns.
  PracticeSessionStats stats() const noexcept;
  // Clear accumulated session statistics without changing the dealer sequence.
  Status reset_stats() noexcept;
  ~PracticeTable();

 private:
  PracticeTable() noexcept;
  struct Impl;
  Impl* impl_;
  friend PracticeTable* practice_open(Solution*, const SolutionPtrVec&, const PracticeOptions&, Status&) noexcept;
  friend PracticeTable* practice_open_files(const std::string&, const StringVec&, const PracticeOptions&,
                                            Status&) noexcept;
  friend void ::gs_api_practice_retain(PracticeTable*) noexcept;
  friend void ::gs_api_practice_release(PracticeTable*) noexcept;
};

// Serialization & aggregation helpers (Decision 5, TR3).
std::string practice_record_json(const PracticeHandRecord& rec) noexcept;
std::string practice_record_text(const PracticeHandRecord& rec) noexcept;
PracticeSessionStats practice_aggregate(const PracticeHandRecordVec& records) noexcept;

// TR5 (docs/design/trainer.md §8, Decision 9): persistent SQLite storage (trainer.sqlite) for trainer
// sessions and hand records, next to the library root. Thread-safe, noexcept, non-destructive.
struct TrainerSessionMeta {
  std::string session_id;
  std::string created;
  std::string name;
  PracticeMode mode = PracticeMode::kPreflopDrill;
  std::string primary_path;
  StringVec postflop_paths;
  std::string start_path = "-";
  SeatRotation rotation = SeatRotation::kFixed;
  int32_t hero_seat = 0;
  uint64_t seed = 1;
  std::string feedback_mode = "practice";  // "practice" | "play"
  FlopDrawMode flop_draw = FlopDrawMode::kNatural;
  uint64_t hands = 0;
  double actual_bb = 0.0;
  double allin_adj_bb = 0.0;
  double aivat_bb = 0.0;
  double ev_loss_bb = 0.0;
};
using TrainerSessionMetaVec = std::vector<TrainerSessionMeta>;

TrainerStore* trainer_store_open(const std::string& db_path, Status& out) noexcept SWIFT_RETURNS_RETAINED;

class SWIFT_SHARED_REFERENCE(gs_api_trainer_store_retain, gs_api_trainer_store_release) SWIFT_UNCHECKED_SENDABLE
    TrainerStore {
 public:
  Status save_session(const TrainerSessionMeta& meta) noexcept;
  Status append_hand(const std::string& session_id, const PracticeHandRecord& rec) noexcept;
  TrainerSessionMetaVec list_sessions(Status& out) noexcept;
  PracticeHandRecordVec load_hands(const std::string& session_id, Status& out) noexcept;
  Status delete_session(const std::string& session_id) noexcept;
  Status export_jsonl(const std::string& session_id, const std::string& out_file) noexcept;
  Status export_hh(const std::string& session_id, const std::string& out_file) noexcept;
  std::string db_path() const noexcept;
  ~TrainerStore();

 private:
  TrainerStore() noexcept;
  struct Impl;
  Impl* impl_;
  friend TrainerStore* trainer_store_open(const std::string&, Status&) noexcept;
  friend void ::gs_api_trainer_store_retain(TrainerStore*) noexcept;
  friend void ::gs_api_trainer_store_release(TrainerStore*) noexcept;
};

// TR4 (docs/design/trainer.md §7.4, Decision 10; docs/design/tr4.md): representative flop subsets (25 / 49 /
// 95 / 184 / all 1,755 canonical flops) and resumable flop-set batch solving (first slice of the Job Queue).
struct FlopSubsetEntry {
  std::string board;       // canonical 3-card flop string, e.g. "AsKd7c"
  int32_t flop_index = 0;  // canonical index in [0, 1755)
  double weight = 0.0;     // calibrated weight (sums to 1.0 over the subset)
};
using FlopSubsetEntryVec = std::vector<FlopSubsetEntry>;

struct FlopSubsetPreset {
  Status status;
  std::string id;     // "25" | "49" | "95" | "184" | "all"
  std::string label;  // human-readable label
  int32_t count = 0;
  FlopSubsetEntryVec flops;
};
using FlopSubsetPresetVec = std::vector<FlopSubsetPreset>;

FlopSubsetPresetVec flop_subset_presets() noexcept;
FlopSubsetPreset flop_subset_preset(const std::string& id, Status& out) noexcept;

struct FlopSetRequest {
  // Either `spot_json` (postflop spot template whose start.board is replaced per flop) OR `blueprint_file` +
  // `blueprint_path` (preflop path to a 2-way or 3-way flop root projected per flop via Solution::project).
  std::string spot_json;
  std::string blueprint_file;
  std::string blueprint_path;
  std::string blueprint_tree_json;  // optional postflop tree override when projecting from blueprint

  std::string subset_id = "25";     // "25" | "49" | "95" | "184" | "all" | "custom"
  FlopSubsetEntryVec custom_flops;  // used when subset_id == "custom"

  std::string out_dir;       // directory for <board>.isol files and flopset.json manifest
  std::string library_root;  // optional: index each solved flop into this Library root

  std::string engine_id;  // "" = auto ("hu_postflop" for 2 seats, "mw3_postflop" for 3 seats)
  EngineOptions engine_options;
  Targets targets;
  SaveMode save_mode = SaveMode::kLean;
  bool resume = true;
};

enum class FlopItemState : int32_t {
  kPending = 0,
  kRunning = 1,
  kDone = 2,
  kFailed = 3,
  kSkipped = 4,
};

struct FlopSetItem {
  int32_t index = 0;
  std::string board;
  double weight = 0.0;
  std::string spot_key;
  std::string file;
  FlopItemState state = FlopItemState::kPending;
  uint32_t iterations = 0;
  double exploitability_pct = -1.0;
  double wall_s = 0.0;
  std::string error;
};
using FlopSetItemVec = std::vector<FlopSetItem>;

struct FlopSetProgress {
  Status status;
  bool running = false;
  bool finished = false;
  bool cancelled = false;
  std::string family_key;
  std::string manifest_path;
  int32_t total = 0;
  int32_t done = 0;
  int32_t failed = 0;
  int32_t skipped = 0;
  int32_t current_index = -1;
  std::string current_board;
  double elapsed_s = 0.0;
  FlopSetItemVec items;
};

FlopSetJob* flopset_create(const FlopSetRequest& req, Status& out) noexcept SWIFT_RETURNS_RETAINED;
FlopSetProgress flopset_load_manifest(const std::string& manifest_or_dir) noexcept;

class SWIFT_SHARED_REFERENCE(gs_api_flopset_retain, gs_api_flopset_release) SWIFT_UNCHECKED_SENDABLE FlopSetJob {
 public:
  Status start() noexcept;
  Status stop() noexcept;
  FlopSetProgress progress() const noexcept;
  FlopSetProgress wait() noexcept;
  ~FlopSetJob();

 private:
  FlopSetJob() noexcept;
  struct Impl;
  Impl* impl_;
  friend FlopSetJob* flopset_create(const FlopSetRequest&, Status&) noexcept;
  friend void ::gs_api_flopset_retain(FlopSetJob*) noexcept;
  friend void ::gs_api_flopset_release(FlopSetJob*) noexcept;
};

}  // namespace gs::api
