// C3' app core, MC21b: the Preflop Tree Editor (docs/design/mc21.md §8; gui.md §2.11) over MC21a's per-node and
// pattern edits of a preflop rules tree (tree.edits, spot_v2.md §5.9; selectors node_paths.md §9).
//
// * Helpers (pure; also the setup tab's): tree.edits read from and written into a spot, the normal order of the
//   list (mc21.md §6, so the indices shown are the file's), fresh `hint`s, the setup tab's summary line, and the
//   re-anchor candidates of stale edits (§4.4: the stale step's node read with spot_outline from a selector).
// * PreflopTreeEditorModel: the window's model, U9's pattern (TreeEditorModel): a draft edit list over the
//   document's spot, staged one op at a time with in-window undo / redo; Apply hands back the spot to write as
//   one document undo step. Every query runs on a QueryWorker with epoch cancellation and is bounded: the node
//   shown and its children (describe_tree depth 1, the whole-tree counts and the edited decisions come with it),
//   the same node in the document's tree for the "below this spot" diff, one compile for a pattern's match
//   count or an Add size preview, and one outline per stale edit (at most kMaxStaleCandidates). Only Spots ▾
//   reads the whole outline, on request.
//
// Toolkit-free; UI thread only (the worker posts back through UiPoster). gs::api and the standard library.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/query_worker.hpp"
#include "app/spot_selector.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// ---- Selectors (node_paths.md §9) -----------------------------------------------------------------------------

struct PfStep {
  std::string seat;  // the seat id ("BTN"); "" when the step has none
  char kind = 'F';   // F X C A R
  int rank = 0;      // R<k>of<n>: k (1-based); 0 for "R" and the other kinds
  int count = 0;     // R<k>of<n>: n; 0 for "R"
};
std::vector<PfStep> parse_pf_selector(std::string_view selector);  // "-" -> {}; malformed steps kept as read
std::string pf_step_action(const PfStep& s);                       // "F", "R", "R2of3"
std::string pf_selector_text(const std::vector<PfStep>& steps);    // "-" when empty

// ---- tree.edits in a spot ------------------------------------------------------------------------------------

// The spot (or gs.spotdoc/2) with tree.edits set to `edits` (compact JSON object texts; removed when empty) and,
// when given, tree.open_limps (true writes it, false removes it). Every other key and the key order are kept.
// nullopt when the text is not a JSON object with a tree object.
std::optional<std::string> with_tree_edits(std::string_view spot_or_doc_json, const std::vector<std::string>& edits,
                                           std::optional<bool> open_limps = std::nullopt);
// The normal order of mc21.md §6 for edits whose `at` is already a selector (what the editor writes): patterns
// (a `when`) first in list order, then node edits stable-sorted by `at`, at each node the menu ops in list order
// before the raise removes by rank, a repeated raise remove dropped. `note` and `hint` stay with their edit.
std::vector<std::string> normal_edit_order(const std::vector<std::string>& edits);
// The engine's normal form of a described list (TreeDescription::normalized_json's tree.edits, in the order above)
// with each edit's `note` and `hint` carried over; `at` of every node edit is the resolved selector. `edits` as
// given when the spot did not normalize (stale edits) or the lists do not pair up.
std::vector<std::string> normalized_edits(const std::vector<std::string>& edits, const gs::api::TreeDescription& d);
// Fresh hints (mc21.md §4.4): every edit with an `at` that resolves gets "hint": the C4 path of its node.
std::vector<std::string> with_hints(const std::vector<std::string>& edits, const gs::api::PreflopEditStatusVec& st);

// The setup tab's "Tree edits" row (mc21.md §8.1): "No edits", "3 spots, 1 pattern edited", "2 edits no longer
// match" (error).
struct TreeEditsSummary {
  int total = 0, node_edits = 0, patterns = 0, spots = 0, stale = 0;
  std::string text;
  bool error = false;
};
TreeEditsSummary summarize_tree_edits(const std::vector<std::string>& edits, const gs::api::TreeDescription& d);

// ---- Re-anchoring (mc21.md §4.4) -----------------------------------------------------------------------------

struct ReanchorCandidate {
  std::string label;   // "BTN:R2of2 (Raise 2.5bb, the same amount)"
  std::string at;      // the edit's new `at` (a stale selector step replaced); "" when `action` changes instead
  std::string action;  // remove_action stale at /action: the new action
  int64_t amount = 0;  // the candidate raise's amount (chips)
  bool exact = false;  // the amount the edit was written for (its hint, or the tree before the change)
};
struct StaleEditInfo {
  int index = -1;
  std::string message;
  std::vector<ReanchorCandidate> candidates;
  int preselect = -1;  // the one exact candidate, else the nearest amount (-1 when no reference amount)
  bool unresolved = false;  // past the query budget: no candidates looked up (the editor lists them)
};
inline constexpr size_t kMaxStaleCandidates = 16;  // stale edits examined per query (one outline each)
// The stale edits of a described spot (`d` from describe_tree of `spot_json`, whose tree.edits are `edits`) with
// their candidates: the raises at the node the stale step names. `old_paths` (optional, per edit): the C4 path the
// edit resolved to before a change (the setup tab's prompt), else the edit's `hint`, gives the reference amount.
// One outline query per distinct node (edits stranded by one change share it); past `max_queries` distinct nodes the
// edits are `unresolved` (the setup tab asks on the UI thread: it passes a small budget).
std::vector<StaleEditInfo> stale_edits(const std::string& spot_json, const std::vector<std::string>& edits,
                                       const gs::api::TreeDescription& d,
                                       const std::vector<std::string>& old_paths = {},
                                       size_t max_queries = kMaxStaleCandidates);
// `edits` with edit `index` re-anchored to `c` (its `at` or `action` replaced, its hint dropped).
std::vector<std::string> reanchored(const std::vector<std::string>& edits, size_t index, const ReanchorCandidate& c);

// ---- The editor's model ------------------------------------------------------------------------------------------

enum class PfEditScope : uint8_t { kThisSpot = 0, kInLine = 1, kSimilar = 2 };
enum class PfEditFilter : uint8_t { kAll = 0, kThisSpot = 1, kPatterns = 2, kStale = 3 };

// One action of the node shown (the node panel's rows and the "below this spot" column): offered in the draft,
// or given by the rules and removed by an edit (struck), or a disabled row the cap or open limps forbid.
struct PfActionRow {
  std::string token;     // C4 token ("F", "C", "R1000", "A10000"); "" for a disabled row
  std::string label;     // "Fold", "Call 2.5bb", "Raise 10bb", "All-in 100bb", "Limp"
  std::string pot_text;  // "38% pot" for raises, else ""
  std::string source;    // "Rule 4 · Facing an open, SB / BB · 4x", "Edit #2 · this spot", "Heads-up cap"
  std::string note;      // "raised to the minimum raise", "same amount as 4x", or a disabled row's reason
  std::string below;     // "+23 decisions · 3 flop roots", "−22 decisions", "18 decisions", "flop (3-bet pot)"
  std::string tail;      // where the action leads when not a decision: "flop · 3-bet pot", "showdown", "fold"
  bool offered = false;  // checked
  bool struck = false;   // the rules give it, an edit removed it
  bool edited = false;   // the accent dot: an edit gives, changed or removed it
  bool changed = false;  // its subtree differs from the document's tree (the marker on the chip)
  bool enabled = false;  // the checkbox takes a click
  bool steppable = false;  // a decision below: the chip steps in
  bool disabled_row = false;  // the cap's call, a limp while open limps are off
  bool offer_open_limps = false;  // the row's "Turn on open limps"
};

struct PfEditRow {
  int index = 0;            // into tree.edits (the normal order: the file's)
  std::string badge;        // "Menu", "Add", "Remove", "Pattern"
  int kind = 0;             // 0 menu, 1 add, 2 remove, 3 pattern
  std::string scope;        // "This spot", "In this line", "Every similar spot"
  std::string title;        // the spot ("BB vs BTN open 2.5bb") or the pattern's terms
  std::string summary;      // "sizes 11bb, 13bb", "add 3bb", "remove Call"
  std::string status;       // "applied", "no effect", "matches no spot", "stale", "error"
  std::string message;      // the diagnostic (stale: the step and what the node offers)
  std::string path;         // where a click jumps (C4), "" when nowhere
  bool stale = false, error = false, here = false;
  std::vector<ReanchorCandidate> candidates;  // stale: Re-anchor ▾
  int preselect = -1;
};

struct PfScopeTerm {
  std::string label;  // "BB", "facing an open", "from BTN", "opened by CO", "heads-up"
  bool on = true;
};
struct PfAnchor {
  std::string label;     // "From BTN's raise to 2.5bb"
  std::string selector;  // the anchor node's selector
};

struct PfQuestion {  // the window asks (Delete of an edit others sit below)
  std::string message, detail, accept, destructive;
  size_t index = 0;
  std::vector<size_t> also;  // the edits that go stale without it
};

class PreflopTreeEditorModel {
 public:
  explicit PreflopTreeEditorModel(UiPoster post);
  ~PreflopTreeEditorModel();
  PreflopTreeEditorModel(const PreflopTreeEditorModel&) = delete;
  PreflopTreeEditorModel& operator=(const PreflopTreeEditorModel&) = delete;

  // Opens on a document's spot (its tree.edits are the draft) at a node (C4 path or selector; "-" the root).
  // Read-only in browse mode (provenance and marks only).
  void open(const std::string& spot_json, bool read_only, const std::string& at = "-");
  // The document changed under the window: its base and, when nothing is staged, its edits.
  void refresh_base(const std::string& spot_json, std::function<void(bool)> on_done = {});
  // Two spots equal but for tree.edits and tree.open_limps (the editor's own keys).
  static bool same_base(const std::string& a, const std::string& b);
  static std::string preflop_target(const std::string& at);  // a browser path -> the preflop node it went through
  bool base_matches(const std::string& spot_json) const { return same_base(base_spot_, spot_json); }

  // ---- Navigation.
  bool take_action(size_t row);       // an offered row with a decision below
  bool back();
  bool root();
  bool navigate(const std::string& path_or_selector);
  void request_spots();               // Spots ▾ over the edited tree (the whole outline, on the worker)
  const std::vector<SpotEntry>& spots() const { return spots_; }
  bool spots_ready() const { return spots_rev_ == revision_draft_ && !spots_busy_; }
  bool spots_busy() const { return spots_busy_; }
  bool choose_spot(size_t index);

  // ---- Scope (mc21.md §8.2): this spot (`at`), every similar spot in this line (`when` + an anchor), every
  // similar spot (`when`). Terms are chips the user can drop; the match count is the pattern's decisions.
  void set_scope(PfEditScope s);
  PfEditScope scope() const { return scope_; }
  const std::vector<PfScopeTerm>& terms() const { return terms_; }
  void set_term(size_t i, bool on);
  const std::vector<PfAnchor>& anchors() const { return anchors_; }
  size_t anchor() const { return anchor_; }
  void set_anchor(size_t i);
  std::string scope_text() const;  // "similar = BB · facing an open · from BTN · heads-up   matches 1 decision"

  // ---- Staged ops (each one in-window undo step; refused while busy, read-only, or nothing applies).
  bool toggle_action(size_t row);
  bool add_size(const std::string& text);
  void preview_size(const std::string& text);  // the amount Add would give, on the worker
  const std::string& size_preview() const { return preview_text_; }
  bool size_preview_error() const { return preview_error_; }
  bool reset_spot();                 // the node edits at this node go (patterns stay)
  bool turn_on_open_limps();         // tree.open_limps on with the next Apply (an edit-added limp needs it)
  bool delete_edit(size_t index);    // asks (question()) when other edits would go stale without it
  bool remove_edits(std::vector<size_t> indices);
  bool reanchor(size_t index, size_t candidate);
  bool undo();
  bool redo();
  bool clear_all();
  bool revert();
  bool can_undo() const { return !past_.empty() && !read_only_ && !question_; }
  bool can_redo() const { return !future_.empty() && !read_only_ && !question_; }
  const std::optional<PfQuestion>& question() const { return question_; }
  // 0 accept (remove them too), 1 cancel, 2 destructive (only this one).
  void answer(int choice);

  // ---- Apply: the draft in the normal form with fresh hints, the open-limps setting when turned on.
  bool can_apply() const;
  std::string applied_spot_json() const;
  std::string applied_summary() const;  // "3 spots, 1 pattern edited"

  // ---- What the window shows.
  const std::vector<SeatChip>& seats() const { return seats_; }
  const std::vector<PfActionRow>& rows() const { return rows_; }
  const std::vector<PfEditRow>& edit_rows() const { return edit_rows_; }
  std::vector<PfEditRow> filtered_edits(PfEditFilter f) const;
  int stale_count() const;
  const std::string& path() const { return path_; }
  const std::string& selector() const { return selector_; }
  std::string node_title() const;    // "BB facing BTN open 2.5bb · Pot 4bb · 99bb behind"
  std::string stats_text() const;    // "Decisions 522 → 568 (+46) · Flop roots 49 → 55 (+6)"
  std::string node_kind_text() const;  // "" at a decision; "Flop (3-bet pot)", "Showdown", "Hand over"
  bool at_decision() const { return node_kind_ == gs::api::NodeKind::kDecision; }
  bool node_capped() const { return node_capped_; }  // more players in after the actor than the flop allows
  const std::string& error_text() const { return error_text_; }
  const std::string& status_text() const { return status_text_; }
  bool busy() const { return busy_ || checking_; }
  bool idle() const { return !busy_ && !checking_ && !spots_busy_ && (!worker_ || worker_->idle()); }
  // Ops take effect: not read-only, the view answered, no check in flight, no question open (its indices hold).
  bool can_edit() const;
  bool read_only() const { return read_only_; }
  bool dirty() const;
  bool open_limps_pending() const { return draft_.open_limps.has_value(); }
  const std::vector<std::string>& edits() const { return draft_.edits; }
  std::string draft_spot_json() const;
  double big_blind() const { return bb_; }
  int64_t decisions() const { return draft_dec_; }
  int64_t base_decisions() const { return base_dec_; }
  uint64_t revision() const { return revision_; }

  std::function<void()> on_changed;

 private:
  struct Draft {
    std::vector<std::string> edits;
    std::optional<bool> open_limps;
    bool operator==(const Draft&) const = default;
  };
  struct Job;
  struct Result;
  struct Shared;

  void stage(Draft next, const std::string& status);
  void submit(std::function<void(bool)> on_done = {}, bool preview_only = false);
  bool apply_result(Result r);  // false: resubmitted (the normal form on open)
  std::string spot_for(const std::vector<std::string>& edits) const;
  const std::vector<std::string>& draft_rule_words() const;
  std::vector<std::string> step4_raises() const;
  bool stage_keeping_ranks(Draft next, const std::string& status);
  bool remove_now(std::vector<size_t> indices);
  void rebuild_rows();
  void rebuild_edit_rows();
  void rebuild_scope();
  void parse_spot_meta();
  std::string when_json() const;  // the scope's `when` (terms on), "" at this spot
  std::string at_for_scope() const;  // this spot: the node; in line: the anchor; similar: ""
  std::optional<std::string> op_json(std::string op, const std::string& field, const std::string& value) const;
  std::string position_of_seat_id(const std::string& id) const;
  std::string seat_pos(int seat) const;
  std::string bb_text(int64_t chips) const;
  std::string title_of(const std::vector<PfStep>& steps, const std::vector<std::string>& tokens,
                       const std::string& actor_id) const;
  std::string pattern_text(const std::string& when_json) const;

  UiPoster post_;
  std::shared_ptr<Shared> shared_;
  bool read_only_ = false;
  bool busy_ = false;          // a query in flight
  bool view_pending_ = false;  // ... one that changes the view (not a size preview): ops wait for it
  bool checking_ = false;      // a delete's dependency check or a rank rewrite on the worker
  std::vector<std::function<void(bool)>> waiting_;  // refresh_base's callers: the next settled result answers
  uint64_t revision_ = 0, revision_draft_ = 0, spots_rev_ = ~uint64_t(0);

  std::string base_spot_;    // the document's spot (its edits are the "original")
  Draft original_, draft_;
  std::vector<Draft> past_, future_;
  std::optional<PfQuestion> question_;

  // The spot's seats: ids, positions, bb.
  std::vector<std::string> seat_ids_, seat_pos_;
  std::string limps_spot_;  // the document's spot with the standard rules for open limps on ("" when n/a)
  std::vector<std::string> limps_rule_words_;
  std::vector<std::string> rule_words_;  // tree.preflop[i] in words, without its menu ("Facing an open, SB / BB")
  double bb_ = 100;
  bool open_limps_base_ = false;
  int max_players_ = 2;     // tree.max_postflop_players
  bool node_capped_ = false;

  // The node shown (the last answer).
  std::string path_ = "-", selector_ = "-";
  gs::api::NodeKind node_kind_ = gs::api::NodeKind::kDecision;
  int node_actor_ = -1, node_rule_ = -1;
  std::string node_pot_type_;
  int64_t node_pot_ = 0;
  std::vector<int64_t> node_stacks_;
  gs::api::ActionVec node_actions_, node_base_actions_, base_node_actions_;
  gs::api::ActionProvenanceVec node_prov_;
  std::vector<int32_t> node_edits_;
  std::vector<int64_t> child_dec_, child_flop_, base_child_dec_, base_child_flop_;
  std::vector<gs::api::NodeKind> child_kind_;
  std::vector<std::string> child_pot_type_;
  bool base_node_found_ = false;
  gs::api::PreflopEditStatusVec statuses_;
  gs::api::PreflopEditedNodeVec edited_;
  std::vector<StaleEditInfo> stale_;
  int64_t draft_dec_ = 0, base_dec_ = 0, draft_flop_ = 0, base_flop_ = 0;
  bool draft_ok_ = true;      // the draft builds without errors (Apply allowed)
  std::string preview_size_, preview_text_;
  bool preview_error_ = false;

  PfEditScope scope_ = PfEditScope::kThisSpot;
  std::vector<PfScopeTerm> terms_;
  std::vector<std::string> term_json_;  // per term: the `when` members it writes (a JSON object text)
  std::vector<PfAnchor> anchors_;
  size_t anchor_ = 0;
  int64_t matches_ = -1;

  std::vector<SeatChip> seats_;
  std::vector<PfActionRow> rows_;
  std::vector<PfEditRow> edit_rows_;
  std::vector<SpotEntry> spots_;
  bool spots_busy_ = false;
  std::string error_text_, status_text_;

  // Declared last, reset first: the worker joins before any member it might post to dies.
  std::unique_ptr<QueryWorker> worker_ = std::make_unique<QueryWorker>();
};

}  // namespace gs::app
