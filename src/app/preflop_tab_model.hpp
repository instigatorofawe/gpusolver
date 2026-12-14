// C3' app core: the preflop setup and calculation tab of a preflop document (MC7; docs/design/mc7.md §2).
//
// Same three-column workflow as the HU tree-building tab (gui.md §2.3): the game on the left (seats, stack
// depth, rake, the raise sizes of the standard profile or push/fold, open limps and the heads-up cap, shown
// as settings of the spot's rules tree), presets in the centre (the user's 6-max 100bb default, heads-up and
// 3-handed 100bb, push/fold depths), and on the right the calculation column gated by the engine's
// capabilities and metrics (stop conditions in the primary metric's unit, engine mode, threads, profile, the
// tree and memory figures, the trace and the log).
//
// UA3 (unified_app.md §3.6): the Postflop section under the game (MC7b's "Play postflop" made a section): on or off,
// the bet and raise sizes of each street in the HU tree tab's sizes grammar, the betting cap, and the card abstraction
// preset with its build state (cached / missing / building).
//
// Every edit is one undo step of the document (DocumentModel::update). A field keeps an invalid draft (shown
// with its message, Build blocked) until it is fixed or another edit replaces it. UI thread only.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/abstraction_builds.hpp"   // UA7
#include "app/abstraction_library.hpp"  // UA7
#include "app/preflop.hpp"
#include "app/rake_library.hpp"
#include "app/workspace.hpp"

namespace gs::app {

class PreflopTabModel {
 public:
  explicit PreflopTabModel(Workspace& ws);

  // ---- Text fields (index = PreflopTabModel::Field order; the .slint side binds by index).
  // The game's size fields are lists ("4x, 5.5x"; PreflopSizes). MC20b appended its fields after UA3's, so the
  // indices of the earlier fields stay (index 5 was the blinds' 3-bet, now the SB's; 6 the 4-bet, now in position).
  enum FieldId : int {
    kStack = 0, kOpen, kSbOpen, kBbVsLimp, kThreebetIp, kThreebetSb, kFourbetIp,  // the game
    kMaxSeconds, kMaxIterations, kTarget, kThreads,                               // the calculation
    // UA3: the Postflop section (tree.postflop's sizes, both roles; the betting cap of every street, in bets:
    // tree.raise_cap + 1, as the HU tree tab shows it).
    kPostflopFlopBet, kPostflopFlopRaise, kPostflopTurnBet, kPostflopTurnRaise, kPostflopRiverBet,
    kPostflopRiverRaise, kPostflopRaiseCap,
    // MC20b: the BB's 3-bet, the squeeze, the 4-bet out of position, the cold 4-bet ("" = the general sizes for
    // the optional ones), and one open per non-blind position (slot k = the k-th of open_positions(seats): UTG ..
    // BTN; "" = the default open; disabled past the seat count).
    kThreebetBb, kSqueeze, kFourbetOop, kColdFourbet,
    kOpenAt0, kOpenAtLast = kOpenAt0 + 7,
    kFieldCount
  };
  static bool size_field(int i) {
    return (i >= kOpen && i <= kFourbetIp) || (i >= kThreebetBb && i <= kOpenAtLast);
  }
  static bool optional_size_field(int i) {  // "" = no rule of its own
    return i == kSqueeze || i == kColdFourbet || (i >= kOpenAt0 && i <= kOpenAtLast);
  }
  struct Field {
    std::string id, label, text, placeholder, tip, message;
    std::string mark;  // MC21b: "edited at 2 spots" (a size field whose rule tree edits override somewhere)
    std::string mark_path;  // the first such spot (C4), where the editor opens
    bool enabled = true;
    bool error = false;
    int rev = 0;  // moves when the text is pushed from the document (the view replaces its text then)
  };
  const std::vector<Field>& fields() const { return fields_; }
  // Typing: kept as a draft; Return / focus loss commits it (one undo step) when it is valid.
  void edit_field(int index, const std::string& text);
  void commit_field(int index);

  // ---- Choices and flags (ids: "pf.profile", "pf.seats", "pf.rake", "pf.mode", "pf.perf", "pf.abstraction" (UA3),
  // "pf.stop_on" (MC18), "pf.capped_raises" (MC20b: tree.capped_raises, item 0 "allin" / absent, 1 "rules"; not
  // for push / fold); "pf.open_limps", "pf.postflop"). MC18: "pf.stop_on" is the stop metric, Targets::target_seat:
  // item 0 the primary metric, then one item per seat whose best-response gain the job reports (gain_pct_seat<s>:
  // locks on an exact game, the seats it covers; stop_on_seats()). A chosen seat whose gain is not reported keeps its
  // item, marked "not reported" (the job then stops on the primary metric, and the target's label and unit say so).
  // choice_enabled also answers for the flag "pf.open_limps".
  int choice(std::string_view id) const;
  std::vector<std::string> choice_items(std::string_view id) const;
  void set_choice(std::string_view id, int index);
  bool flag(std::string_view id) const;
  void set_flag(std::string_view id, bool on);  // "pf.open_limps"; "pf.postflop" (MC7b)
  bool choice_enabled(std::string_view id) const;

  // ---- Presets (the centre column). Filtered by variant family (PL7a: PLO documents list plo_preflop_presets()).
  const std::vector<PreflopPreset>& presets() const;
  int preset_selected() const;  // the preset the document equals, -1 when none
  void load_preset(size_t index);

  // ---- What the setup means (read-only lines of the left column).
  const PreflopSetup& setup() const { return setup_; }
  bool is_omaha() const { return is_omaha_variant(setup_.variant); }
  bool is_pot_limit() const { return setup_.limit == "pl"; }
  // PL7a: muted game caption beside "Preflop game" ("PLO4 · pot-limit"); empty for NLHE no-limit (NLHE unchanged).
  std::string game_label() const;
  bool readable() const { return readable_; }  // false: not a preflop spot this tab reads (controls disabled)
  std::string seats_line() const;                // "UTG 100bb · HJ 100bb · ... · BB 100bb" (preflop order)
  // MC20b: the positions of the per-position open fields (kOpenAt0 + k), open_positions(seats); empty heads-up
  // and when the spot is not readable.
  std::vector<std::string> open_positions() const;
  std::vector<std::string> rule_lines() const;   // the rules tree in words, one line per rule
  std::string cap_line() const;                  // the heads-up cap and open limps as settings
  std::string custom_note() const;               // why a profile / rake is "custom", "" otherwise
  std::string diagnostics_text() const;          // the rule compiler's first error or warning, "" when none

  // ---- UA5: the Rake choice ("pf.rake", unified_app.md §3.8): None, 5% cap 4bb (50NL), 5% cap 0.6bb (500NL) (items
  // 0..2, the presets as before), then the rake library's other structures (the tiered examples, the user's), then
  // "As in the spot file: <its rake in words>" when the document's rake is none of them, and last "Custom..." (the
  // controller opens the rake editor sheet; set_choice ignores that item). A structure is written into game.rake in
  // the spot's chips (one undo step, "Change Rake"); the document keeps the rake, not the structure's name.
  void set_rake_library(const RakeLibrary* library);  // nullptr: the built-in structures only
  int rake_editor_item() const;                        // the index of "Custom..."
  std::optional<RakeStructure> rake_item(int index) const;  // the structure of an item (nullopt: the file's, Custom...)
  // The document's rake in big blinds, named as the library's structure with the same rake ("" when none has it).
  RakeStructure current_rake() const;
  bool apply_rake(const RakeStructure& s);  // the editor's Use: one undo step "Change Rake"; false when nothing changed

  // ---- UA3: the Postflop section.
  const std::optional<PostflopMenu>& postflop_menu() const { return menu_; }  // nullopt while postflop is off
  bool postflop_editable() const;  // the sizes and betting cap fields take edits
  std::string postflop_note() const;  // the section's line: what it edits, or why it only shows
  // The card abstraction the engine options name, and its state in the abstraction cache (read when asked: a stat or
  // two, so the tab can refresh it on its timer while a `gsabs build` runs).
  struct AbstractionState {
    gs::api::AbstractionFileState state = gs::api::AbstractionFileState::kMissing;
    std::string label;   // "Cached", "Missing", "Building", "" when postflop is off
    std::string detail;  // the file, or how to build it
    // UA7: the settings that build it (a preset's, or the library entry's), whether Build is offered (Missing, the
    // settings known, no other build running), and whether the app's own build is the one running.
    std::optional<gs::api::AbstractionBuildSpec> spec;
    bool can_build = false;
    bool app_build = false;
  };
  AbstractionState abstraction_state() const;
  // ---- UA7 (docs/design/ua7.md §4.2): the picker lists the presets, the library's other entries, the document's own
  // (when none of them), then "Custom..." (the abstraction sheet). A pending build: the app's build this document
  // waits on (a custom one: its state shows Building until it ends, when the controller writes its fingerprint).
  void set_abstraction_sources(const AbstractionLibrary* library, const AbstractionBuilds* builds);
  int abstraction_editor_item() const;  // the index of "Custom..."
  void set_pending_build(uint64_t id) { pending_build_ = id; }
  uint64_t pending_build() const { return pending_build_; }
  // Writes the abstraction into the engine options (fingerprint, file_hint, buckets): one undo step "Change Card
  // Abstraction"; false when nothing changed (or browse mode). A change clears the pending build (the user's later
  // choice wins over "Use in this document when built").
  bool apply_abstraction(const std::string& fingerprint, const std::array<uint32_t, 3>& buckets);

  // ---- The calculation column, capability-gated.
  std::string engine_line() const;               // "nlhe_mccfr_stub: synthetic preflop engine (stub)"
  MetricDisplay metric() const { return primary_metric_display(ws_.engine_id()); }
  std::string target_label() const;              // "Average positive regret (mbb/hand)"; MC18: a seat's gain
  std::string target_unit() const;               // the stop metric's unit ("mbb/hand"; "% pot" for a gain)
  // MC18: the metric the job stops on (JobCore's stop_metric): the target seat's gain where the job reports it,
  // else the primary metric. The target's label, unit and the trace follow it.
  MetricDisplay stop_metric() const;
  std::vector<int> stop_on_seats() const;  // the seats of "pf.stop_on" items 1.. (reported gains, the chosen seat)
  bool gain_reported(int seat) const;      // the job reports gain_pct_seat<seat>
  bool exact_values() const;               // the job's ev_seat<s> are exact (the exact evaluator: nashconv_mbb)
  struct InfoRow {
    std::string label, value;
    bool warn = false;
  };
  std::vector<InfoRow> tree_rows() const;        // engine, mode, tree size, memory (after Build), capabilities
  std::vector<std::string> capability_notes() const;  // "values are estimates (sampled)", "no node locking", ...

  // ---- MC18: node locks (the calculation column's "Node locks" section). Shown while locks hold or a seat's
  // gain is the stop metric: the locked nodes, the best-response gains where the engine reports them (exact
  // games), and the exploit's value per seat: the locked solve's ev_seat<s> against the values from before the
  // first lock (Workspace::unlocked_values).
  bool locks_shown() const;
  std::vector<InfoRow> lock_rows() const;
  std::string seat_name(int seat) const;  // the seat's position ("BTN"); "Seat 3" past the setup

  // ---- MC21b (mc21.md §8.1, §8.4): the Tree edits row, and the prompts before a change that would leave node edits
  // without their spot (Re-anchor / Remove them / Cancel), a seat-count change with node edits (they go, patterns
  // stay) and a preset over edits (Discard). A change that asks is not written until answer_prompt; each answer
  // that writes is one undo step.
  std::string tree_edits_text() const { return edits_.text; }  // "No edits", "3 spots, 1 pattern edited", ...
  bool tree_edits_error() const { return edits_.error; }        // edits no longer match (Build is blocked)
  int tree_edit_count() const { return edits_.total; }
  struct Prompt {
    enum class Kind : uint8_t { kStale, kSeats, kPreset } kind = Kind::kStale;
    std::string title, message, detail, accept, destructive, cancel = "Cancel";
  };
  const std::optional<Prompt>& prompt() const { return prompt_; }
  void answer_prompt(int choice);  // 0 accept (re-anchor; change seats; discard), 1 cancel, 2 destructive (remove them)

  bool can_build() const;      // no invalid draft and no rule error
  std::string blocked_text() const;

  // Re-reads the document (after undo / redo, paste, a preset): fields without a pending draft follow it.
  void sync();
  uint64_t revision() const { return revision_; }  // bumps whenever something shown changed

 private:
  void set_field_text(int i, const std::string& text);
  static void set_blueprint_engine(SpotDocument& d, const PreflopSetup& s);  // MC7b: engine options follow tree.postflop
  bool apply(const std::string& label, const PreflopSetup& s);
  bool write(const std::string& label, const PreflopSetup& s, const std::vector<std::string>* edits);  // MC21b
  void read_tree_edits();  // MC21b: the Tree edits row and the field marks (cached per spot text)
  void load_preset_now(size_t i);
  bool commit_targets(int i, const std::string& text, std::string& msg);
  std::string field_text_from_doc(int i) const;
  std::string validate(int i, const std::string& text) const;

  bool postflop_field(int i) const { return i >= kPostflopFlopBet && i <= kPostflopRaiseCap; }
  bool abstraction_active() const;  // postflop on, not push/fold: the abstraction choice and its state apply
  bool commit_postflop(int i, const std::string& text);

  // The choices and flags, one table entry each (preflop_tab_model.cpp): nullptr for an unknown id.
  struct ChoiceSpec;
  struct FlagSpec;
  static const ChoiceSpec* find_choice(std::string_view id);
  static const FlagSpec* find_flag(std::string_view id);

  Workspace& ws_;
  PreflopSetup setup_;
  std::optional<PostflopMenu> menu_;  // UA3: tree.postflop as the Postflop section reads it
  // UA5: the Rake choice's items: a structure, the file's rake, or Custom... (the editor).
  struct RakeItem {
    std::string title;
    std::optional<RakeStructure> structure;
    bool editor = false;
  };
  std::vector<RakeItem> rake_items() const;
  const RakeLibrary* rake_lib_ = nullptr;
  // UA7: the picker's items (presets, the library's others, the document's own, Custom...).
  struct AbstractionItem {
    std::string title, fingerprint;
    std::array<uint32_t, 3> buckets{0, 0, 0};
    enum Kind : uint8_t { kPreset, kLibrary, kDocument, kEditor } kind = kPreset;
  };
  std::vector<AbstractionItem> abstraction_items() const;
  const AbstractionLibrary* abs_lib_ = nullptr;
  const AbstractionBuilds* abs_builds_ = nullptr;
  uint64_t pending_build_ = 0;
  bool readable_ = true;  // the document's spot is a preflop spot the setup reads
  std::vector<Field> fields_;
  std::vector<std::optional<std::string>> drafts_;
  int open_seats_ = -1;  // the seat count the per-position open fields were last labelled for  // an uncommitted (or invalid) text per field
  uint64_t revision_ = 0;
  std::string diag_;
  mutable std::string est_key_, est_text_;  // tree_rows(): the estimate of the spot it was asked for
  // MC21b: the spot's tree edits as the row shows them (read once per spot text), the change waiting on a prompt.
  struct EditsRead {
    std::string key;  // the spot text read
    std::string text = "No edits";
    bool error = false;
    int total = 0;
    std::vector<std::pair<std::string, std::string>> marks;  // field key ("open", "threebet_bb", ...) -> mark, path
    std::vector<int> mark_count;
  } edits_;
  std::optional<Prompt> prompt_;
  struct PendingChange {
    std::string label;
    PreflopSetup setup;
    std::vector<std::string> accept_edits, destructive_edits;  // the tree.edits each answer writes
    size_t preset = 0;
    std::string spot;  // the document's spot when asked: an answer after it changed is dropped
  } pending_;
};

}  // namespace gs::app
