// C3' app core: preflop spots for the preflop browser (MC7; docs/design/mc7.md, preflop_scope.md §7.6).
//
// * Spot shape and engine routing: a preflop-rooted gs.spot/2 (spot_v2.md §2) runs on an N-seat engine
//   (nlhe_mccfr, or the synthetic nlhe_mccfr_stub), a postflop-rooted one on the HU engine.
// * PreflopSetup: the presets of the preflop setup tab compiled to a gs.spot/2 spot (spot_v2.md §5.7 profile:
//   open 2.5bb, SB 3bb, 3-bet 3x in position and 4x from the blinds, 4-bet 2.2x, then all-in; or push/fold),
//   and read back from a spot (a rule list that is not one of the profiles is "custom": kept as it is).
//   Restrictions stay settings of the spot's rules tree (max_postflop_players, open_limps), never structure.
// * Engine metrics for display (capability-gated calculation column): label and unit of the primary metric.
//
// gs::api and the standard library only (gui_contracts.md §1); the .cpp uses the vendored nlohmann json.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/spot_document.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// ---- Spot shape and engines -------------------------------------------------------------------------------

// True for a gs.spot/2 spot (or a gs.spotdoc/2 holding one) that starts preflop (start.street "preflop", or a
// rules tree without start.street). False for postflop spots and for text that is not JSON.
bool is_preflop_spot(std::string_view spot_or_doc_json);
// Seats of a spot (seats[].length), 0 when absent.
int spot_seat_count(std::string_view spot_or_doc_json);

// The preflop engine paired with a postflop engine id: "hu_postflop_stub*" / "hu_postflop_fixtures" ->
// "nlhe_mccfr_stub"; anything else -> "nlhe_mccfr" when the registry lists it (MC6), else the stub.
std::string default_preflop_engine(std::string_view hu_engine_id);
bool is_stub_engine(std::string_view engine_id);  // a synthetic engine (its numbers mean nothing)
// Whether gs::api::engines() lists `engine_id` (MC6 lists nlhe_mccfr; MC0's stub is never listed).
bool engine_listed(std::string_view engine_id);

// check_spot's diagnostics of a preflop spot without the HU engine's "needs an MCCFR engine" error (MC6 adds
// check_spot_for(engine, spot), which answers for the engine; until then the app filters that one).
std::vector<gs::api::Diagnostic> preflop_diagnostics(const std::string& spot_json);

// ---- Positions ----------------------------------------------------------------------------------------------

// Canonical position names in seat order (spot_v2.md §3): HU [BB, SB]; N >= 3: SB, BB, early ... late, BTN.
std::vector<std::string> position_names(int seats);
// Seat indices in preflop action order (HU: SB, BB; N >= 3: seat 2 .. N-1, then SB, BB).
std::vector<int> preflop_order(int seats);

// ---- Presets ------------------------------------------------------------------------------------------------

enum class PreflopProfile : uint8_t { kStandard, kPushFold, kCustom };
enum class RakePreset : uint8_t { kNone, kLow, kHigh, kCustom };  // none / 5% cap 4bb (50NL) / 5% cap 0.6bb (500NL)
std::string_view rake_preset_title(RakePreset r);                  // "None", "5%, cap 4bb (50NL)", ...

// The raise sizes of the standard profile, in the gs.spot/2 size grammar ("2.5bb", "3x").
struct PreflopSizes {
  std::string open = "2.5bb";       // non-SB seats when unopened
  std::string sb_open = "3bb";      // the SB when folded to
  std::string bb_vs_limp = "4x";    // the BB over the SB's limp
  std::string threebet_ip = "3x";   // level 1 (facing an open), non-blind seats
  std::string threebet_oop = "4x";  // level 1 from the blinds
  std::string fourbet = "2.2x";     // level 2; level 3 and up: fold, call or all-in
  bool operator==(const PreflopSizes&) const = default;
};

struct PreflopSetup {
  PreflopProfile profile = PreflopProfile::kStandard;
  int seats = 6;
  double stack_bb = 100;  // equal stacks (unequal stacks keep their spot as "custom" stacks)
  RakePreset rake = RakePreset::kNone;
  bool open_limps = false;          // tree.open_limps (spot_v2.md §5.3 rule 4a); off: only the SB completes
  int max_postflop_players = 2;     // tree.max_postflop_players (the heads-up cap); shown, not edited
  PreflopSizes sizes;
  // Read back from a spot: what the setup cannot express is kept verbatim.
  bool equal_stacks = true;
  std::string custom_rules_json;    // kCustom: tree.preflop as found (JSON array)
  std::string custom_rake_json;     // RakePreset::kCustom: game.rake as found
  std::string ante_json;            // game.ante when not "none" (kept; the presets post none)
  bool operator==(const PreflopSetup&) const = default;

  // "6-max 100bb, rake-free", "Heads-up push/fold 10bb", "3-handed 100bb, 5% cap 4bb (50NL)".
  std::string title() const;
};

// gs.spot/2 text (compact) for a setup: bb = 100 chips, sb 50, integer chips, seats named by position.
std::string preflop_spot_json(const PreflopSetup& s);
// Reads a preflop-rooted gs.spot/2 (or a gs.spotdoc/2 holding one). nullopt for anything else.
std::optional<PreflopSetup> preflop_setup_from_spot(std::string_view spot_or_doc_json);
// A new document for a setup: the spot, the engine block (nlhe_mccfr, engine defaults) and the targets
// (stop by time: target_metric 0, max_seconds per profile).
SpotDocument preflop_document(const PreflopSetup& s);
// Validates one size of the grammar ("2.5bb", "3x"; positive). Empty = valid; else the message.
std::string check_size(std::string_view text);

struct PreflopPreset {
  std::string key;    // "6max_100bb", "hu_100bb", "pf_6max_10bb", ...
  std::string title;  // the Presets list and File ▸ New from Template ▸ "Preflop: …"
  std::string tip;
  PreflopSetup setup;
};
// The user's 6-max 100bb game first (the default), then heads-up and 3-handed 100bb, then push/fold depths.
const std::vector<PreflopPreset>& preflop_presets();
const PreflopPreset* find_preflop_preset(std::string_view key);

// ---- Engine metrics (the capability-gated calculation column) -----------------------------------------------

struct MetricDisplay {
  std::string id, label, unit;  // "avg_pos_regret_mbb", "Average positive regret", "mbb/hand"
  bool lower_is_better = true;
  bool exploitability = false;  // the HU engine's exploitability in % of the pot (a target in % pot)
};
// The primary metric of an engine: from engines() when listed, else from the id ("hu_postflop*" ->
// exploitability_pct, "% pot"; "nlhe_mccfr*" / "pushfold_exact" -> avg_pos_regret_mbb, "mbb/hand").
MetricDisplay primary_metric_display(std::string_view engine_id);
// "12.3 mbb/hand", "0.27% pot".
std::string format_metric(const MetricDisplay& m, double value);

}  // namespace gs::app
