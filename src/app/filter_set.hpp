// C3' app core, U7: the hand filter of the Browser (gui.md §5.1 `FilterSet`; docs/design/ui_u7.md). The
// Range Explorer's row clicks, a typed filter expression and the suit rows select a part of the range; the
// grid, the combo tiles, the action boxes, the graph's markers and the explorer's counts then show only the
// hands that pass. Toolkit-free; microseconds per node (one pass over the 1326 combos per seat).
//
// The state (FilterSet) is what the user did: explorer picks (outlined rows), or a typed expression (no
// outlines), plus the suit rows. HandFilter is its compiled form, a predicate over one seat's combos at a node.
//
// Expression syntax (the reference product's visible forms, ui_u7.md §1.1):
//   expr  := and ('||' and)*            and := unary ('&&' unary)*
//   unary := '!' unary | '(' expr ')' | term
//   term  := key | 'made:'key | 'draw:'key | 'flag:'key | ('eq' | 'ev') cmp N | '"'custom group'"'
//          | rank ('A' = any hand holding an ace) | range text ('AKs', 'QQ+', 'AhKh', 'A5s-A2s')
//   cmp   := '<' | '<=' | '>' | '>=';  eq in % equity, ev in % of the node's pot
// A bare key resolves made category -> draw row -> draw flag -> custom group name. Row clicks print the
// canonical form: one clause per explorer group, the group's picks OR-ed, its negated picks AND-ed, the
// clauses AND-ed: "(two_pair || top_pair) && (flush_draw)", "(!third_pair && !low_pair)", "(eq >= 75)".
// The suit rows are a separate clause and never part of the expression.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/cards.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// ---- Draw rows: the engine's exclusive draw classes, the backdoor class split in the app core ---------------
// (user decision Q2: "Backdoor flush (2 cards)", "(1 card)" and "Backdoor straight"; no engine change). Order:
// weakest first (the enum value); the explorer lists them strongest first.
enum class DrawRow : uint8_t {
  kNoDraw, kOvercards, kBackdoorStraight, kBdfd1, kBdfd2, k4Out, k8Out, kFlushDraw, kNutFlushDraw, kComboDraw,
  kCount
};
struct DrawRowDef {
  DrawRow row;
  std::string key;    // "bdfd_2card", "flush_draw" (the engine's class keys where they are the same)
  std::string label;  // "Backdoor flush (2 cards)", "Flush draw"
};
const std::vector<DrawRowDef>& draw_rows();  // strongest first
// The row of a combo with draw flags `flags` (gs::api::DrawFlag bits) on a board.
DrawRow draw_row_of(uint16_t flags, int combo);

// ---- State ---------------------------------------------------------------------------------------------------

// A user-defined explorer row: a name and a filter expression (Customize… "Name; expression" lines).
struct CustomGroup {
  std::string name, expression;
  bool operator==(const CustomGroup&) const = default;
};
using CustomGroups = std::vector<CustomGroup>;

// One explorer pick: a row id and whether it is negated (right click). Row ids: "made:<key>", "draw:<key>",
// "eq:<lo>-<hi>" / "ev:<lo>-<hi>" in percent with an open end left out ("eq:75-", "ev:-25"), "custom:<name>".
struct RowPick {
  std::string row;
  bool negated = false;
  bool operator==(const RowPick&) const = default;
};

struct FilterSet {
  std::vector<RowPick> picks;  // explorer clicks, in click order (outlined rows)
  std::string typed;           // a typed expression (used when there are no picks; rows are not outlined)
  std::vector<uint8_t> suits;  // per hand card (high card first): allowed suits, bit = card_suit; 0 = any
  // PL6 (docs/design/pl6.md §3.5): one more clause, ANDed with the others: hold'em range text ("AKs,QQ+") for
  // hold'em, a PL2 hand expression ("AA**:$ds") for PLO (plo_filter_text). Empty = none (every hold'em result
  // and the view-state text are then exactly as before).
  std::string hand_expr;
  // PL7c (docs/design/plo_ui.md §4.1, §6.1): PLO suit-class chip bitmask (bit = PloSuitChip; 0 = any / inactive).
  // Kept as a separate clause of the filter (never part of the expression), just as `suits` is for NLHE.
  uint8_t suit_classes = 0;
  bool empty() const;          // no clause at all
  bool operator==(const FilterSet&) const = default;
};

// The expression the filter field shows: the picks' canonical form, else the typed text.
std::string filter_expression(const FilterSet& f);
// The canonical form of `picks` (groups made, draw, eq, ev, custom; within a group in the explorer's order).
std::string picks_expression(const std::vector<RowPick>& picks);
// The term a row id stands for ("top_pair", "eq >= 50 && eq < 75", "\"TRASH\""); "" for an unknown id.
std::string row_term(std::string_view row_id);
// The explorer group of a row id ("made", "draw", "eq", "ev", "custom").
std::string_view row_group(std::string_view row_id);

// A row click: plain click toggles the row, right click (negated) toggles the negated row; a pick of the
// other polarity is replaced. A typed expression is dropped (the clicks start over).
FilterSet toggled_pick(const FilterSet& f, std::string_view row_id, bool negated);
// A suit click on row `row` (0 = the high card): plain = that suit only, or any again when it already was;
// additive (⌘ / Ctrl) = add or remove the suit. `rows` is the hand's card count.
FilterSet toggled_suit(const FilterSet& f, int row, int suit, bool additive, int rows);
// A typed expression replaces the picks.
FilterSet with_typed(const FilterSet& f, std::string text);

// ---- Compiled form -------------------------------------------------------------------------------------------

struct FilterTerm {
  enum class Kind : uint8_t { kMade, kDraw, kBackdoorAny, kFlag, kEquity, kEv, kCombos, kTrue };
  Kind kind = Kind::kTrue;
  int id = 0;                   // kMade: MadeCategory; kDraw: DrawRow; kFlag: the flag's bit
  double lo = -1e300, hi = 1e300;  // kEquity / kEv: lo <= x < hi in percent (hi_incl: x <= hi)
  bool lo_incl = true, hi_incl = false;
  std::shared_ptr<const std::vector<uint8_t>> combos;  // kCombos: 1326, non-zero = member
};
struct FilterNode {
  enum class Op : uint8_t { kAnd, kOr, kNot, kTerm };
  Op op = Op::kTerm;
  std::vector<FilterNode> kids;
  FilterTerm term;
};

struct FilterParse {
  std::optional<FilterNode> expr;  // nullopt for an empty text or an error
  std::string error;               // "unknown name 'foo'", "expected ')'"
  int error_pos = -1;              // byte offset in the text
  uint32_t fields = 0;             // gs::api::Fields the terms read
  bool ok() const { return error.empty(); }
};
FilterParse parse_filter(std::string_view text, const CustomGroups& custom);

// What a predicate reads at one seat of a node. Built once per (node, seat).
class ComboFacts {
 public:
  ComboFacts(const gs::api::NodeView& n, int seat);
  bool has_categories() const { return made_ != nullptr; }
  uint8_t made(int c) const { return made_ ? made_[c] : 255; }
  uint16_t flags(int c) const { return flags_ ? flags_[c] : 0; }
  DrawRow draw(int c) const { return draw_[size_t(c)]; }
  bool has_equity() const { return eq_ != nullptr; }
  bool has_ev() const { return ev_ != nullptr && pot_ > 0; }
  double equity_pct(int c) const { return eq_ ? 100.0 * double(eq_[c]) : 0; }
  double ev_pct(int c) const { return ev_ && pot_ > 0 ? 100.0 * double(ev_[c]) / pot_ : 0; }

 private:
  const uint8_t* made_ = nullptr;
  const uint16_t* flags_ = nullptr;
  const float* eq_ = nullptr;
  const float* ev_ = nullptr;
  double pot_ = 0;
  std::vector<DrawRow> draw_;
};
bool eval_filter(const FilterNode& e, const ComboFacts& f, int combo);
// Whether combo `c`'s cards fit the suit rows (some assignment of the cards to the rows, high card first).
bool suits_pass(const std::vector<uint8_t>& suits, int combo);

class HandFilter {
 public:
  HandFilter() = default;
  // Compiles `f`. A typed expression that does not parse leaves the hand clause out (error() says why); the
  // caller keeps its last good FilterSet in that case.
  static HandFilter compile(const FilterSet& f, const CustomGroups& custom);
  bool active() const { return expr_.has_value() || suits_active_; }
  bool has_hand_clause() const { return expr_.has_value(); }
  uint32_t fields() const { return fields_; }  // gs::api::Fields the predicate reads (0 when inactive)
  const std::string& expression() const { return expression_; }
  const std::string& error() const { return error_; }
  int error_pos() const { return error_pos_; }
  // 1326 bytes for `seat`: 1 = passes (all 1 when inactive).
  std::vector<uint8_t> mask(const gs::api::NodeView& n, int seat) const;
  bool passes(const ComboFacts& f, int combo) const;

 private:
  std::optional<FilterNode> expr_;
  std::vector<uint8_t> suits_;
  bool suits_active_ = false;
  uint32_t fields_ = 0;
  std::string expression_, error_;
  int error_pos_ = -1;
};

// ---- Customize… text ("Name; expression" per line) -------------------------------------------------------------

struct CustomParse {
  CustomGroups groups;
  std::vector<std::string> errors;  // "line 2: unknown name 'foo'"
};
// One group per non-empty line; a line without ';' uses the expression as its name. Every expression must
// parse (with the groups defined so far and later ones: references to other groups are allowed, cycles not).
CustomParse parse_custom_groups(std::string_view text);
std::string custom_groups_text(const CustomGroups& groups);

// The short syntax help the filter field's "?" shows.
std::string filter_syntax_help();

// ---- PLO (PL6 / PL7c, docs/design/pl6.md §3.4-§3.5, plo_ui.md §6.1-§6.2) -----------------------------------
//
// For K-card games the filter runs engine-side: the FilterSet becomes the text of
// gs::api::HandTableQuery::filter. The typed box keeps the hold'em outer grammar; where hold'em takes range
// text, PLO takes a PL2 hand expression: the whole box is PL2 when it uses no outer-grammar token
// ("AA**:$ds"), otherwise PL2 goes in braces ("{AA**:$ds} && made:top_set"). Picks print as their row ids
// ("made:top_set"), OR-ed within an explorer group and AND-ed across groups; hand_expr and suit_classes are
// ANDed as braced PL2 clauses.

enum class PloSuitChip : uint8_t {
  kDs = 0,           // double-suited ($ds)
  kSs = 1,           // single-suited ($ss; PLO4/5 only)
  kRainbow = 2,      // rainbow ($r; PLO4 only)
  kThreeSuited = 3,  // three of one suit (xxxy)
  kMonotone = 4,     // four+ of one suit (xxxx)
  kTripleSuited = 5, // triple-suited (xxyyzz; PLO6 only)
  kCount = 6,
};

struct PloSuitChipDef {
  PloSuitChip chip = PloSuitChip::kDs;
  std::string key;    // "ds", "ss", "r", "3s", "m", "ts"
  std::string label;  // short chip text ("ds", "ss", "r", "3s", "m", "ts")
  std::string tip;    // tooltip ("Double-suited ($ds)")
  std::string pl2;    // PL2 pattern for this variant ("$ds", "xxxy", ...)
};

// Suit-class chips offered for `variant` ("plo4", "plo5", "plo6").
std::vector<PloSuitChipDef> plo_suit_chips(std::string_view variant);
// Toggle a suit-class chip bit on `f.suit_classes` (`solo`: select only this chip, or clear if already solo).
// Resets `suit_classes` to 0 when all chips valid for `variant` are active, so `FilterSet::empty()` agrees with
// `plo_suit_class_expr()`.
FilterSet toggled_suit_class(const FilterSet& f, PloSuitChip chip, bool solo = false,
                             std::string_view variant = "plo4");
// PL2 union expression for active `suit_classes` bits ("" when 0 or all variant chips active).
std::string plo_suit_class_expr(uint8_t suit_classes, std::string_view variant);
// Combine two PLO filter expressions with `&&`, wrapping any whole-PL2 operand in `{...}` so FilterParser
// never fails with kParseError.
std::string combine_plo_filters(const std::string& a, const std::string& b, const std::string& variant = "plo4");

struct PloFilterText {
  std::string text;        // the query filter ("" = no clause); the valid parts only
  std::string error;       // the first error ("" = none); its part is left out of `text`
  std::string error_part;  // "typed", "picks" or "hand_expr"
  int error_pos = -1;      // byte offset of the error in that part's text
  int error_len = 0;
  gs::api::HandRangeDiagnosticVec warnings;  // PL2 warnings, offsets into their part's text
  bool whole_pl2 = false;                    // the typed part was read as one PL2 expression
  bool suits_ignored = false;                // hold'em suit rows were set; they do not apply to PLO
  uint32_t reads = 0;                        // what the filter reads (HandFilterCheck::reads)
};
// `variant`: "plo4", "plo5", "plo6". `custom` (PL7c): per-family PLO custom groups for expanding `"Name"` and
// `custom:<name>` picks; when empty, a `custom:` pick yields an error naming custom groups.
PloFilterText plo_filter_text(const FilterSet& f, const std::string& variant, const CustomGroups& custom = {});
// The PLO form of the picks (made / draw / flag / eq / ev / pair / suits / custom groups).
std::string plo_picks_expression(const std::vector<RowPick>& picks, std::string* error = nullptr,
                                 const CustomGroups& custom = {}, const std::string& variant = "plo4");
// Canonical expression shown in the filter field for PLO (round-trip safe for made/draw/flag/pair/suits/eq/ev/custom).
std::string plo_filter_display_expression(const FilterSet& f, std::string_view variant = "plo4");
// Human-readable muted caption of what is applied ("Filter: {AA**:$ds} · ds · Made: Top set").
std::string plo_filter_caption(const FilterSet& f, const PloFilterText& compiled, std::string_view variant);

// PL7c: per-family PLO custom groups defaults and validator (plo_ui.md §6.1).
CustomGroups default_plo_custom_groups();
CustomParse parse_plo_custom_groups(std::string_view text, const std::string& variant = "plo4");
std::string plo_filter_syntax_help();

// PL7c (plo_ui.md §6.1, D-8): live filter field editor that retains the last valid filter clause while the user
// types an incomplete or invalid expression, and drops the typed clause only on commit (Return / focus lost).
// Works identically for both NLHE and PLO.
class LiveFilterEditor {
 public:
  void set_committed(const FilterSet& f);
  const FilterSet& committed() const { return committed_; }
  const std::string& draft() const { return draft_; }
  const std::string& error() const { return error_; }
  int error_pos() const { return error_pos_; }
  int error_len() const { return error_len_; }
  bool using_last_valid() const { return using_last_valid_; }
  bool converted_suits() const { return converted_suits_; }

  // Called on every keystroke; returns true if `committed()` changed.
  bool edit(const std::string& text, bool is_omaha, const std::string& variant, const CustomGroups& custom);
  // Called on Return or focus loss; if the current draft is invalid, drops the typed hand clause and returns true.
  bool commit(bool is_omaha, const std::string& variant, const CustomGroups& custom);

 private:
  FilterSet committed_;
  std::string draft_;
  std::string error_;
  int error_pos_ = -1;
  int error_len_ = 0;
  bool using_last_valid_ = false;
  bool converted_suits_ = false;
};

}  // namespace gs::app
