// gs.spot/2 rule layer: the preflop-rooted spot as the rule compiler sees it (docs/design/spot_v2.md §3-5).
//
// MC3 (docs/design/mc3.md). A RulesSpot is the game (blinds, antes, chip unit), the seats (ids and starting
// stacks, in postflop action order with the button last) and the `tree` object of a preflop-rooted gs.spot/2
// document with tree.kind "rules": the settings (`max_postflop_players`, `open_limps`, `capped_raises`), the
// preflop rule list and the postflop matchers. Nothing here assumes a seat count: 2 to 10 seats, any cap,
// open limps on or off. The executable reference of the semantics is tools/mccfr/rules_tree.py;
// preflop_tree.hpp compiles a RulesSpot into the public preflop tree.
//
// Standard library only (the JSON front end keeps nlohmann private), so the MCCFR engine, tools and the
// stub can use it without the heads-up engine (CTest gs_core_header_check_gs_mccfr_rules).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gs::mccfr::rules {

inline constexpr int kMinSeats = 2;
inline constexpr int kMaxSeats = 10;
inline constexpr int kMaxRaiseSizes =
    8;  // gs.spot/2 `raise` maxItems (gs.sol/2 tree/v2 stores u8 child counts)

// A finding about a spot, addressed by a JSON pointer into the gs.spot/2 document (spot_v2.md §8); the same
// fields as gs::api::Diagnostic, so check_spot can forward them unchanged (MC6).
struct Diagnostic {
  enum Severity : int32_t { kInfo = 0, kWarning = 1, kError = 2 };
  int32_t severity = kError;
  std::string pointer;
  std::string message;
};
using Diagnostics = std::vector<Diagnostic>;
bool has_error(const Diagnostics& d);

// Canonical position names in seat order (spot_v2.md §3): HU [BB, SB]; N >= 3: SB, BB, then the non-blind
// seats from early to late, the button last. Empty outside 2..10.
std::vector<std::string> position_names(int seats);
// Blind seats as seat indices: HU the button (seat 1) posts the small blind; N >= 3 seats 0 and 1.
inline int sb_seat(int seats) { return seats == 2 ? 1 : 0; }
inline int bb_seat(int seats) { return seats == 2 ? 0 : 1; }

// What the actor faces (spot_v2.md §5.1).
enum class Facing : uint8_t { kUnopened, kLimp, kRaise, kAllIn };
const char* facing_name(Facing f);

// A flop root's pot type is its level: 0 limped, 1 srp, 2 3bp, 3 4bp, >= 4 5bp+ (spot_v2.md §5.5).
enum class PotType : uint8_t { kLimped, kSrp, k3bp, k4bp, k5bpPlus };
inline constexpr int kPotTypes = 5;
const char* pot_type_name(PotType t);
inline PotType pot_type_of_level(int level) { return PotType(level < 4 ? level : 4); }

// Action kinds a rule may allow (bit set over `allow`). kAllowAllIn is "the largest legal raise": the
// `allow` tokens "allin" and "max" both set it. Under no-limit it is the all-in; under pot-limit the pot-limit
// maximum, an all-in only when the effective stack is at most that maximum (PL3r, docs/design/pl3r.md §3).
enum AllowBit : uint8_t {
  kAllowFold = 1,
  kAllowCheck = 2,
  kAllowCall = 4,
  kAllowRaise = 8,
  kAllowAllIn = 16
};

// game.limit (plo.md §2.1, §5). The rule layer's own std-only enum, named as gs::BetLimit (gpusolver/variant.hpp):
// the rule layer's headers use the standard library only.
enum class Limit : uint8_t { kNoLimit, kPotLimit };
const char* limit_text(Limit l);  // "nl", "pl"
// The variants the rule layer accepts (plo.md §2.1): "nlhe", "plo4", "plo5", "plo6". Hole cards per seat, 0 for
// an unknown name; the deck's seat limit is (52 - 5) / hole cards (plo.md §2.3).
int variant_hole_cards(std::string_view variant);
inline int deck_seat_limit(int hole_cards) { return hole_cards > 0 ? (52 - 5) / hole_cards : 0; }

// A raise-to size (spot_v2.md §5.4): N big blinds, N times the current bet or N chips, plus M bb per caller.
struct RaiseSize {
  enum class Unit : uint8_t { kBb, kTimes, kChips };
  Unit unit = Unit::kBb;
  double value = 0;          // > 0
  double per_caller_bb = 0;  // the optional "+Mbb/caller" suffix; 0 = none
};
// "2.5bb", "3x", "250c", each optionally followed by "+1bb/caller"; the schema's grammar exactly (positive
// decimal numbers without exponent or leading zeros). False for anything else.
bool parse_raise_size(std::string_view text, RaiseSize& out);
// Canonical text ("2.5bb", "3x+1bb/caller"; shortest round-trip numbers), the form spot normalization writes.
std::string raise_size_text(const RaiseSize& s);

// `when` of a preflop rule (spot_v2.md §5.2): every predicate given must hold; unset fields are -1 / empty.
struct When {
  int level = -1, level_gte = -1, level_lte = -1;
  uint8_t facing = 0;                 // bit (1 << Facing); 0 = any
  std::vector<std::string> position;  // canonical names (spot_v2.md §3); empty = any
  std::vector<std::string> seat;      // seat ids; empty = any
  int ip_vs_aggressor = -1;           // -1 unset, 0 false, 1 true
  // MC21a (docs/design/mc21.md §3.3): the canonical position of the last aggressor / of the seat that made the
  // first raise is listed; never at level 0. Empty = any.
  std::vector<std::string> aggressor_position, opener_position;
  int in_pot_after_gte = -1, in_pot_after_lte = -1, limpers_gte = -1, callers_gte = -1;
  double eff_bb_lte = -1, eff_bb_gte = -1;
  bool always() const;  // no predicate: matches every node
};

// MC21a: one step of an edit selector (node_paths.md §9; docs/design/mc21.md §4.2): `[seat ":"]` then F, X, C,
// A (the node's fold, check, call, all-in), R (its only sized raise) or R<k>of<n> (the k-th smallest of its n sized
// raises). Readers also accept a C4 chip step R<to> / A<to> (`chips` >= 0), which normalization resolves to the
// selector form. Kinds are numbered as ActKind (preflop_tree.hpp).
struct SelStep {
  enum Kind : uint8_t { kFold, kCheck, kCall, kRaise, kAllIn };
  std::string seat;  // empty: any actor
  Kind kind = kFold;
  uint8_t rank = 0, count = 0;  // raises: R = 1 of 1; R<k>of<n>: k of n (n = 2..9)
  int64_t chips = -1;           // a C4 chip step's amount; -1 = selector form
  std::string text() const;     // "BTN:R2of2", "F", "R250" (as parsed)
  bool operator==(const SelStep&) const = default;
};
// `text` is "-" (no step: the first decision) or steps joined by "/". False for anything else.
bool parse_selector(std::string_view text, std::vector<SelStep>& out);
// One step; `seat_ok` = false for remove_action's `action` (no seat, no chip form).
bool parse_sel_step(std::string_view text, SelStep& out, bool seat_ok = true);
std::string selector_text(const std::vector<SelStep>& steps);  // "-" when empty

// MC21a: one entry of tree.edits (spot_v2.md §5.9; docs/design/mc21.md §3). Targets: `at` only = that node;
// `when` only = every decision where it holds (a pattern); both = every decision at or below `at` where it holds.
inline constexpr int kMaxEdits = 1024;
struct PreflopEdit {
  enum class Op : uint8_t { kSetMenu, kAddSize, kRemoveAction };
  Op op = Op::kSetMenu;
  bool has_at = false, has_when = false, has_allow = false, has_raise = false;
  std::vector<SelStep> at;
  When when;
  uint8_t allow = 0;                  // set_menu: AllowBit set
  std::vector<uint8_t> allow_tokens;  // set_menu: the AllowBit of each `allow` token as written
  std::vector<RaiseSize> raise;       // set_menu
  RaiseSize size;                     // add_size
  SelStep action;                     // remove_action (no seat, no chips)
  std::string note, hint;             // display only (not in the normalized spot)
  bool pattern() const { return has_when; }
  bool raise_remove() const { return op == Op::kRemoveAction && action.kind == SelStep::kRaise; }
};
const char* edit_op_name(PreflopEdit::Op op);  // "set_menu", "add_size", "remove_action"

struct PreflopRule {
  When when;
  uint8_t allow = 0;  // AllowBit set
  std::vector<RaiseSize> raise;
};

// `when` of a tree.postflop entry; the sizes tree itself belongs to the postflop engine (MC10).
struct PostflopRule {
  uint8_t pot_types = 0;  // bit (1 << PotType); 0 = any
  int players = 0;        // 0 = any
};

// `tree.leaf_model` (MC8, docs/design/mc8.md; spot_v2.md §5.6): the value of a flop root that no tree.postflop
// entry matches (a leaf).
//  * kEquity (the default): the live hands show down on the dealt board, i.e. each wins the pot with its
//    all-in equity.
//  * kEqr (equity realization): every contested pot is split in proportion to factor x equity of its eligible
//    seats, share_s = f_s e_s / sum_t f_t e_t (preflop_scope.md §4.3: "pot x equity x realization factor,
//    normalized so values sum to the pot"). e = the class-level all-in equity of the seats' hand classes
//    (heads-up: the 169 x 169 table; three seats: the three-way pot shares); f by the root's pot type, the
//    number of live seats with chips behind (2 or 3) and the seat's position among them (first to act
//    postflop first). A live seat already all-in has factor 1. Only the ratios of a pot's factors matter.
enum class LeafKind : uint8_t { kEquity, kEqr };
inline constexpr int kEqrMaxPlayers = 3;  // EQR factors exist for flops of 2 and 3 seats with chips behind

// Realization factors per pot type (PotType order): heads_up[t] = {OOP, IP}, three_way[t] = {OOP, MID, IP}.
struct EqrFactors {
  std::array<std::array<double, 2>, kPotTypes> heads_up{};
  std::array<std::array<double, 3>, kPotTypes> three_way{};
  bool operator==(const EqrFactors&) const = default;
};
// The documented default table (mc8.md §2): a heuristic, not a measurement.
EqrFactors default_eqr_factors();

struct LeafModel {
  LeafKind kind = LeafKind::kEquity;
  EqrFactors eqr = default_eqr_factors();
  // The factor of the seat at `pos` (0 = first to act postflop) among `players` (2 or 3) seats with chips.
  double factor(PotType t, int players, int pos) const {
    return players == 2 ? eqr.heads_up[size_t(t)][size_t(pos)] : eqr.three_way[size_t(t)][size_t(pos)];
  }
};
const char* leaf_kind_name(LeafKind k);  // "equity", "eqr"

// The EQR split of one pot between n (2 or 3) seats: share[i] = factor[i] equity[i] / sum_j factor[j]
// equity[j]; equal shares if that sum is not positive. Shares sum to 1 (up to rounding).
void eqr_split(int n, const double* factor, const double* equity, double* share);

enum class AnteMode : uint8_t { kNone, kEach, kBb };

// tree.capped_raises (MC20a, docs/design/mc20a.md): what an actor held by the cap (rule 1 of spot_v2.md §5.3)
// may raise. kAllIn ("allin", the default when absent): only the all-in (under pot-limit the maximum), the
// rule as it was before MC20a. kRules ("rules"): also the raise sizes of its matching rule when that rule
// allows `raise` (cold 4-bets and squeezes with sizes); calls stay capped either way.
enum class CappedRaises : uint8_t { kAllIn, kRules };
const char* capped_raises_name(CappedRaises c);  // "allin", "rules"

struct RulesSpot {
  // game (chips are integers for preflop-rooted spots; bb = 100 chips in the preflop profiles)
  int64_t chip_unit = 1, bb = 100, sb = 50, ante = 0;
  AnteMode ante_mode = AnteMode::kNone;
  std::string variant = "nlhe";  // game.variant (PL3r): the rule layer has no cards; it sets the limit's
                                 // default and the deck's seat limit
  Limit limit = Limit::kNoLimit;  // game.limit (PL3r): the raise maximum and the meaning of "max" / "allin"
  // seats, in postflop action order (the button last)
  std::vector<std::string> ids;
  std::vector<int64_t> stacks;  // chips at the start of the hand, before blinds and antes
  // tree (kind "rules"); the two settings default to the user's decisions of 2026-12-07
  int max_postflop_players = 2;  // the cap of rule 1; 3 is MC14's option, larger values a later goal
  bool open_limps = false;       // rule 4a: false = only the SB completes when folded to
  CappedRaises capped_raises = CappedRaises::kAllIn;  // rule 1's raises (MC20a); absent = "allin"
  std::vector<PreflopRule> preflop;
  std::vector<PreflopEdit> edits;  // tree.edits (MC21a); empty = the rules' tree, bit for bit
  std::vector<PostflopRule> postflop;
  LeafModel leaf;  // tree.leaf_model (MC8)
  int seats() const { return int(stacks.size()); }
};

// The pot-limit maximum raise (plo.md §5.1) as a street bet-to: call, then raise by the pot after the call,
// cur + pot + (cur - own), with `pot` every commitment and the antes (validate() keeps all chips in 32 bits).
inline int64_t pot_limit_max(int64_t current_bet, int64_t pot, int64_t own_commit) {
  return current_bet + pot + (current_bet - own_commit);
}

// Semantic checks of a RulesSpot that a JSON Schema cannot express (spot_v2.md §8, the rule-layer rows):
// errors for a seat count outside 2..10 (or the variant's deck limit), an unknown variant, duplicate ids, sb > bb, non-positive amounts, a cap below 2, more
// than 8 raise sizes, chips beyond 32 bits (gs.sol/2 tree/v2), EQR leaves with a cap above 3; warnings for a
// position the seat count does not have, a rule after an unconditional one (unreachable) and raise sizes
// without `raise` in `allow`.
Diagnostics validate(const RulesSpot& spot);

struct ParsedSpot {
  RulesSpot spot;
  Diagnostics diagnostics;  // structural errors (pointer to the offending member) and validate()'s findings
  bool ok() const { return !has_error(diagnostics); }
};
// Reads a preflop-rooted gs.spot/2 document with a rules tree, or a gs.spotdoc/2 holding one. Never throws
// for bad input: everything is a diagnostic (not JSON, wrong schema or shape, unknown keys of the rules tree,
// a bad size or predicate, then validate()). Absent settings take their defaults; sb defaults to bb / 2
// rounded down to the chip unit.
ParsedSpot parse_rules_spot(std::string_view json_text);

}  // namespace gs::mccfr::rules
