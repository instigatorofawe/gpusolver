// C3' app core: preflop spots for the preflop browser (MC7; docs/design/mc7.md, preflop_scope.md §7.6).
//
// * Spot shape and engine routing: a preflop-rooted gs.spot/2 (spot_v2.md §2) runs on an N-seat engine
//   (nlhe_mccfr, or the synthetic nlhe_mccfr_stub), a postflop-rooted one on the HU engine.
// * PreflopSetup: the presets of the preflop setup tab compiled to a gs.spot/2 spot (the standard profile: opens,
//   per-position opens, 3-bets in position / SB / BB, squeeze, 4-bets in / out of position and cold, then fold,
//   call or all-in (MC20b; before it spot_v2.md §5.7's seven rules, still read back as the standard profile); or
//   push/fold), and read back from a spot (a rule list that is not one of the profiles is "custom": kept as it
//   is). Restrictions stay settings of the spot's rules tree (max_postflop_players, open_limps, capped_raises),
//   never structure.
// * Engine metrics for display (capability-gated calculation column): label and unit of the primary metric.
//
// gs::api and the standard library only (gui_contracts.md §1); the .cpp uses the vendored nlohmann json.
#pragma once

#include <array>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/spot_document.hpp"
#include "gpusolver/api/engine.hpp"  // AbstractionPreset (UA3)
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// ---- Spot shape and engines -------------------------------------------------------------------------------

// The spot's game.variant ("nlhe", "plo4", "plo5", "plo6"); missing or non-string -> "nlhe".
std::string spot_variant(std::string_view spot_or_doc_json);
// The spot's game.limit ("nl", "pl"); missing -> variant default ("pl" for Omaha, "nl" for NLHE).
std::string spot_limit(std::string_view spot_or_doc_json);
bool is_omaha_variant(std::string_view variant);
bool is_omaha_spot(std::string_view spot_or_doc_json);
// Display label for a variant ("plo4" -> "PLO4", "plo5" -> "PLO5", "plo6" -> "PLO6", "nlhe" -> "NLHE").
std::string variant_display_name(std::string_view variant);
// True for a gs.spot/2 spot (or a gs.spotdoc/2 holding one) that starts preflop (start.street "preflop", or a
// rules tree without start.street). False for postflop spots and for text that is not JSON.
bool is_preflop_spot(std::string_view spot_or_doc_json);
// Seats of a spot (seats[].length), 0 when absent.
int spot_seat_count(std::string_view spot_or_doc_json);
// Chips per big blind of a spot (game.bb), 100 when absent.
double spot_big_blind(std::string_view spot_or_doc_json);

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

// The raise sizes of the standard profile (MC20b, docs/design/mc20b.md). Each field is a list of sizes in the
// gs.spot/2 size grammar ("2.5bb", "3x", "3x+1bb/caller"; spot_v2.md §5.4), comma-separated ("4x, 5.5x"; at most
// kMaxPreflopSizes), as the rule's `raise` list. The optional fields may be "": no rule of their own, so the
// general field's rule applies (open_at: the default open; squeeze: the 3-bets; cold_fourbet: the 4-bets).
// The rule list (first match wins): SB open, per-position opens, open, BB vs limp, [iso-raise], squeeze, SB and BB
// 3-bets (one rule when equal), in-position 3-bet, cold 4-bet, 4-bets in / out of position (one rule when
// equal), then fold / call / all-in facing a 4-bet and more.
struct PreflopSizes {
  // Opens.
  std::string open = "2.5bb";  // non-SB seats when unopened (heads-up: none; the SB is the button)
  std::map<std::string, std::string> open_at;  // per non-blind position ("UTG" -> "3bb"); absent = `open`
  std::string sb_open = "3bb";    // the SB when folded to
  std::string bb_vs_limp = "4x";  // the BB over the SB's limp
  // 3-bets: level 1 (facing an open).
  std::string threebet_ip = "3x";  // non-blind seats (in position of the opener postflop)
  std::string threebet_sb = "4x";  // the SB (also over the BB's raise of its limp)
  std::string threebet_bb = "5x";  // the BB: bigger, a more polar range than the SB's linear one
  // Facing an open and at least one caller (callers_gte 1), every seat; "" = the 3-bet of the seat.
  std::string squeeze = "4.5x+2.5bb/caller";
  // 4-bets: level 2 (facing a 3-bet); level 3 and up: fold, call or all-in.
  std::string fourbet_ip = "2.2x";   // in position of the 3-bettor (ip_vs_aggressor)
  std::string fourbet_oop = "2.5x";  // out of position of the 3-bettor
  // A third player in the pot after the actor (in_pot_after_gte 3): a cold 4-bet by a seat not yet in, and under
  // the heads-up cap also the opener or the caller facing a squeeze. "" = the in / out of position 4-bets.
  std::string cold_fourbet = "2.4x";
  bool operator==(const PreflopSizes&) const = default;
};
inline constexpr int kMaxPreflopSizes = 8;  // per rule (gs.spot/2 `raise` maxItems)
// The positions that may have an open of their own at `seats` (the non-blind seats in seat order: UTG .. BTN).
std::vector<std::string> open_positions(int seats);
// With open limps on, the standard profile adds one rule after the big blind's: a seat facing a limp may
// fold, over-limp (where rule 4b allows it), iso-raise to 3x + 1bb per limper, or go all-in (spot_v2.md
// §5.4).
inline constexpr std::string_view kIsoRaise = "3x+1bb/caller";

struct PreflopSetup {
  PreflopProfile profile = PreflopProfile::kStandard;
  std::string variant = "nlhe";   // PL7a: "nlhe", "plo4", "plo5", "plo6"
  std::string limit = "nl";       // PL7a: "nl" (no-limit) or "pl" (pot-limit)
  int seats = 6;
  double stack_bb = 100;  // equal stacks (unequal stacks keep their spot as "custom" stacks)
  double bb = 100;        // chips per big blind (game.bb): the presets use 100; a file may use another scale
  RakePreset rake = RakePreset::kNone;
  bool open_limps = false;          // tree.open_limps (spot_v2.md §5.3 rule 4a); off: only the SB completes
  int max_postflop_players = 2;     // tree.max_postflop_players (2 heads-up only, or 3 to allow 3-way pots)
  // MC20b: tree.capped_raises "rules" (true: a third player raises its rule's sizes: squeezes, cold 4-bets; MC20a)
  // or "allin" / absent (false: it folds or goes all-in). New documents and the presets with sized raises write
  // "rules"; push / fold writes no member (no sized raises: both values give the same tree).
  bool capped_rules = true;
  // MC7b: heads-up pots play an abstracted postflop (an MC10 blueprint: tree.postflop, the default menu
  // default_postflop_json, and the engine's default abstraction) instead of being paid at equity on the flop.
  bool postflop = false;
  std::string custom_postflop_json;  // tree.postflop as found when it is not the default menu (kept verbatim)
  PreflopSizes sizes;
  // Read back from a spot: what the setup cannot express is kept verbatim (patch_preflop_spot edits only the
  // keys a change touches).
  bool equal_stacks = true;
  // The seats are the canonical positions with equal stacks and nothing else (no ranges, no other ids): only
  // then can the seat count change without losing what the file says about its seats.
  bool plain_seats = true;
  std::string custom_rules_json;    // kCustom: tree.preflop as found (JSON array)
  std::string custom_rake_json;     // RakePreset::kCustom: game.rake as found
  std::string ante_json;            // game.ante when not "none" (kept; the presets post none)
  bool operator==(const PreflopSetup&) const = default;

  // "6-max 100bb, rake-free", "Heads-up push/fold 10bb", "3-handed 100bb, 5% cap 4bb (50NL)".
  std::string title() const;
};

// gs.spot/2 text (compact) for a setup: bb = 100 chips, sb 50, integer chips, seats named by position.
// A new spot (presets, new documents): an edit of an existing spot goes through patch_preflop_spot.
std::string preflop_spot_json(const PreflopSetup& s);
// MC7b: the blueprint's default heads-up postflop menu (tree.postflop, a gs.spot/2 rules list: flop 33/75 %,
// turn and river 50/100 %, raises 3x, three bets a street with the last all-in, all-in at 67 % of the stack;
// schemas/examples/v2/6max_100bb_blueprint.ispot; pot_limit = true uses pot-limit sizes and cap_mode "max") and
// the engine options a blueprint adds: the MC9 default abstraction (B = 1,000 a street, kDefaultAbstraction)
// and its bucket counts.
std::string default_postflop_json(bool pot_limit = false);
inline constexpr const char* kDefaultAbstraction =
    "sha256:83302f478e69102d490a5a33c2ce6781d8d46fc83fee033336696f384409fed3";
// `options_json` (an engine_json object) with the blueprint keys set (on) or removed (off). Keys the options
// already have (another abstraction, other bucket counts) are kept when turning on.
std::string with_blueprint_options(std::string_view options_json, bool on);
// UA3 (unified_app.md §3.6): the setup tab's Postflop section over tree.postflop (a list of rules, each a "sizes"
// tree for the pots it matches: the HU tree tab's sizes grammar, tree.syntax "pio" or "engine"). The section edits
// the menu when it has one shape: every rule's tree is a sizes tree with the same sizes and raise caps, on each street
// both roles have the same bet and raise sizes (entries with only role / bet / raise, sizes as text), and no key would
// change what those sizes mean or be left wrong by an edit: no donk sizes (sizes.donk), no tree.edits (they name size
// paths), no one_size_after_raise, cap_mode "nl" (or absent), and no key the section does not know. Keys that only
// adjust the sizes (all-in thresholds, merging, min bet, ...) are kept as they are. Anything else is shown (the first
// rule's first entry per street) with a note saying why, and kept as the file has it. Null members count as absent;
// members of another type never throw (they make the menu shown only).
struct PostflopMenu {
  std::array<std::string, 3> bet, raise;  // flop, turn, river: the size lists as written ("33,75", "3x")
  std::array<int, 3> raise_cap{-1, -1, -1};  // tree.raise_cap: raises after the opening bet, -1 = no cap
  bool pio_syntax = true;                 // tree.syntax "pio" (default) or "engine"
  bool editable = false;
  std::string note;  // why the section cannot edit it ("" when editable)
  bool operator==(const PostflopMenu&) const = default;
};
// tree.postflop of a preflop spot (or the "spot" of a gs.spotdoc/2) read as the section shows it; nullopt when the
// spot has no tree.postflop (flops paid at equity) or is not a readable preflop spot.
std::optional<PostflopMenu> postflop_menu(std::string_view spot_or_doc_json);
// The spot with every rule's sizes (both roles, each street) and raise caps set from `m`; every other key and the
// key order kept. nullopt when the spot's menu is not one the section edits, or `m` has an invalid size list.
std::optional<std::string> patch_postflop_menu(std::string_view spot_or_doc_json, const PostflopMenu& m);
// The betting cap as the section (and the HU tree tab) shows it: bets a street, the opening bet included, so N bets
// is tree.raise_cap N - 1. With cap_mode "nl" the last bet allowed is all-in only: 3 = a bet, a raise, then an
// all-in; 1 = every opening bet all-in. "3" when the three streets agree, else "3 / 2 / -"; "" = no cap.
// parse_betting_cap reads either form ("-" or "" = no cap) into raise_cap values; nullopt with `error` otherwise
// (1..kMaxBettingCap bets a street).
inline constexpr int kMaxBettingCap = 20;
std::string betting_cap_text(const std::array<int, 3>& raise_cap);
std::optional<std::array<int, 3>> parse_betting_cap(std::string_view text, std::string* error = nullptr);
// The card abstraction a blueprint's engine options name: {fingerprint, buckets a street}, and the preset of
// gs::api::abstraction_presets() it is (-1: another, e.g. a synthetic one or a file from elsewhere). Members that are
// null or of another type read as absent (an all-zero fingerprint as none named, as the engine reads it).
struct BlueprintAbstraction {
  std::string fingerprint;  // "" when the options name none
  std::array<uint32_t, 3> buckets{0, 0, 0};
  int preset = -1;
};
BlueprintAbstraction blueprint_abstraction(std::string_view options_json);
// `options_json` with the abstraction of preset `index` (abstraction_presets()): fingerprint, its cache file name
// as file_hint, and its bucket counts. Unchanged for an index out of range.
std::string with_abstraction_preset(std::string_view options_json, size_t index);
// "Bring-up: 200 buckets a street", "Default: 1,000 buckets a street", "Ladder: 5,000 buckets a street".
std::string abstraction_preset_title(const gs::api::AbstractionPreset& p);

// The setup tab's edit of an existing spot (or of the spot in a gs.spotdoc/2): `to` is the spot's setup
// (preflop_setup_from_spot) with the user's change. Only the keys that change are rewritten, in the spot's
// own chip scale (game.bb): game.rake for the rake; tree.preflop and tree.open_limps for the profile, sizes
// and open limps (a custom rule list stays as it is); every seat's stack for the equal-stack depth; the seats
// array for the seat count (plain seats only). Every other key (ids, ranges, antes, leaf_model, postflop,
// chip_unit, sb, unknown keys) and the key order are kept. nullopt when the text is not a readable preflop
// spot or the change cannot be made without loss (the seat count of non-plain seats, the stack of unequal
// stacks, a seat count with a custom rule list).
std::optional<std::string> patch_preflop_spot(std::string_view spot_or_doc_json, const PreflopSetup& to);
// One rule of a rules tree (a tree.preflop entry's JSON) in words: "Unopened, SB: fold, call, raise 3bb", "Facing a
// 3-bet, in position: fold, call, raise 2.2x, all-in" (the setup tab's lines; MC21b: the editor's provenance).
// With pot_limit = true, "max" / "allin" reads as "pot (max)".
std::string preflop_rule_text(std::string_view rule_json, bool pot_limit = false);
// MC21b: the setup fields each rule of the standard profile's list is generated from, parallel to the list
// (PreflopSizes members: "open", "open_at:UTG", "sb_open", "bb_vs_limp", "iso_raise", "squeeze", "threebet_sb",
// "threebet_bb", "threebet_ip", "cold_fourbet", "fourbet_ip", "fourbet_oop"; none for the catch-all). Empty for
// push / fold and custom rule lists.
std::vector<std::vector<std::string>> standard_rule_keys(const PreflopSetup& s);
// MC21b: tree.edits of a spot (or of the spot of a gs.spotdoc/2), one compact JSON text per entry; empty when absent.
// preflop_setup_from_spot ignores them and patch_preflop_spot keeps them as they are (mc21.md §8.4).
std::vector<std::string> spot_tree_edits(std::string_view spot_or_doc_json);
// Reads a preflop-rooted gs.spot/2 (or a gs.spotdoc/2 holding one). nullopt for anything else.
std::optional<PreflopSetup> preflop_setup_from_spot(std::string_view spot_or_doc_json);
// A new document for a setup: the spot, the engine block (preferred_preflop_engine, engine defaults) and the
// targets (stop by time: target_metric 0, max_seconds per profile).
SpotDocument preflop_document(const PreflopSetup& s);
// The engine a new document of this setup names: `pushfold_exact` for rake-free push/fold with at most its
// max_seats when the registry lists it as a preflop engine (mccfr.md §1: the exact reference), else
// `nlhe_mccfr`.
std::string preferred_preflop_engine(const PreflopSetup& s);
// Whether the registry lists `engine_id` as a preflop engine (caps.preflop) that takes `seats` seats.
bool engine_runs_preflop(std::string_view engine_id, int seats);
// engine_runs_preflop for the spot's seat count, and for `pushfold_exact` also the game it solves: the
// push/fold profile, no rake, no seat ranges, no tree edits (MC21b; a document edited into another game falls back).
bool engine_runs_spot(std::string_view engine_id, std::string_view spot_or_doc_json);
// Validates one size of the grammar ("2.5bb", "3x", "3x+1bb/caller"; positive, a multiple above 1). Empty = valid;
// else the message.
std::string check_size(std::string_view text);
// MC20b: a comma-separated list of sizes (at most kMaxPreflopSizes). `optional`: "" is valid (no rule of its own).
std::string check_sizes(std::string_view text, bool optional = false);
// The list split and trimmed ("4x ,5.5x" -> {"4x", "5.5x"}); its canonical text joins with ", ".
std::vector<std::string> split_sizes(std::string_view text);
std::string sizes_text(std::string_view text);

struct PreflopPreset {
  std::string key;    // "6max_100bb", "hu_100bb", "pf_6max_10bb", ...
  std::string title;  // the Presets list and File ▸ New from Template ▸ "Preflop: …"
  std::string tip;
  PreflopSetup setup;
};
// The user's 6-max 100bb game first (the default), then heads-up and 3-handed 100bb, the 6-max and heads-up
// games with postflop play (MC7b blueprints), then push/fold depths.
const std::vector<PreflopPreset>& preflop_presets();
// PL7a: pot-limit PLO4 preflop / blueprint presets (heads-up 100bb first, the default for kPloPreflop).
const std::vector<PreflopPreset>& plo_preflop_presets();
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
// Any metric of a listed engine (MC18: gain_pct_seat<s>, ev_seat<s>); {id, id, ""} when it does not list it.
MetricDisplay metric_display(std::string_view engine_id, std::string_view metric_id);
// "12.3 mbb/hand", "0.27% pot".
std::string format_metric(const MetricDisplay& m, double value);

}  // namespace gs::app
