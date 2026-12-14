// C3' app core, S2 U3: the model of Tab 1, "Tree building & calculation" (gui.md §2.3, §2.4 v0.1, §6.2 U3),
// over one window's Workspace (its DocumentModel, JobModel and commands). Toolkit-free; UI thread only.
//
// Fields: every text field of setup_fields() has a row here (text, check, revision). Typing is validated
// live; a valid text is written to the document at once (so Build, the estimate and Copy Config always
// see what is on screen), and one typing burst in one field is one undo step ("Edit OOP Range"), closed by
// end_edit() (focus left the field, Return). An invalid text stays in its field, red, with the engine's
// message, and blocks Build (can_build()); the document keeps the last valid value. Changes made elsewhere
// (Edit ▸ Undo, Paste Config, a template, Revert) reach the fields through sync(), which leaves alone a
// field whose document value did not change, so a draft is never overwritten by an unrelated edit.
//
// Also here: toggles and choices, Same sizes / Copy OOP -> IP, swap ranges, the Ranges folder (Load / Save),
// built-in and file templates, the config text (Copy / Paste: gs.spot/2 JSON or Pio's tree configuration),
// the check_spot diagnostics that name no field, the board picker, the range editor sheet, and the Tree
// block's estimate (EstimateWorker: debounced 150 ms, off the UI thread).
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/pk_cards.hpp"
#include "app/plo_range_sheet.hpp"
#include "app/query_worker.hpp"
#include "app/rake_library.hpp"
#include "app/range_sheet.hpp"
#include "app/settings.hpp"
#include "app/spot_estimate.hpp"
#include "app/spot_setup.hpp"
#include "app/spot_templates.hpp"
#include "app/workspace.hpp"
#include "app/library.hpp"

namespace gs::app {

class TreeTabModel {
 public:
  using Clock = std::chrono::steady_clock;

  TreeTabModel(Workspace& ws, const Settings& settings, UiPoster post);
  ~TreeTabModel();
  TreeTabModel(const TreeTabModel&) = delete;
  TreeTabModel& operator=(const TreeTabModel&) = delete;

  void set_settings(const Settings& s);
  Workspace& workspace() { return ws_; }
  bool read_only() const { return ws_.browse_mode(); }
  const SpotSetup* setup() const { return setup_ ? &*setup_ : nullptr; }
  // Moves on every change the tab shows (fields, toggles, notes, estimate, sheet, picker).
  uint64_t revision() const { return revision_; }
  // Called when something changed on its own (an estimate arrived).
  std::function<void()> on_changed;

  // ---- Text fields (index = setup_fields()).
  struct Field {
    std::string text;   // what the field shows: the document's value, or the user's draft
    std::string value;  // the document's value
    FieldCheck check;
    uint32_t rev = 0;   // moves when `text` must be pushed into the widget (not while the user types)
    bool enabled = true;
  };
  const std::vector<Field>& fields() const { return fields_; }
  const Field& field(std::string_view id) const;
  // A keystroke in field `id`: validates; a valid text goes into the document (coalesced undo step).
  // Returns whether the document changed.
  bool edit(std::string_view id, const std::string& text);
  // Focus left the field (or Return): the next keystroke starts a new undo step; a valid text is shown in
  // the document's form ("qs jh 2h" -> "QsJh2h").
  void end_edit();
  bool has_invalid_fields() const;
  std::vector<std::string> invalid_fields() const;  // labels
  // Build is allowed by the tab: no field holds an invalid text and check_spot reports no error.
  bool can_build() const { return !has_invalid_fields() && !has_unmapped_error_; }
  // Human-readable reason Build is blocked, including each invalid field's message ("" when can_build()).
  std::string build_block_reason() const;

  // ---- PL7a (plo_ui.md §3.2, §3.3): Omaha game / limit / pot-limit preview / solve guards.
  bool is_omaha() const { return setup_ && setup_->is_omaha(); }
  bool is_pot_limit() const { return setup_ && setup_->is_pot_limit(); }
  // Supported variants of the document's family from the active engine's Capabilities.variants (e.g. ["plo4", ...]).
  std::vector<std::string> variant_options() const;
  std::vector<std::string> variant_labels() const;
  int variant_index() const;
  bool limit_supported(std::string_view limit) const;
  // Reason a limit radio is disabled ("" when supported), e.g. "This engine solves pot-limit only".
  std::string limit_disabled_reason(std::string_view limit) const;
  // Betting cap's first radio label: PL wording under pot-limit, NL wording under no-limit.
  std::string cap_max_radio_text() const;
  std::string cap_mode_error() const { return cap_mode_error_; }
  // Root pot-limit preview ("Pot-limit at the root: a pot bet is 12; a pot raise over it goes to 48."), "" under nl.
  std::string pot_limit_preview() const;
  // PL7a §3.3: exact-solve guard (e.g. SRP flop on Omaha -> Go disabled with helpful message), "" when allowed.
  std::string solve_block_reason() const;
  bool can_go() const { return solve_block_reason().empty(); }
  bool is_srp_flop_blocked() const;  // true when solve_block_reason() is the SRP-flop guard ("Make this a turn root...")
  // PL7a (plo_ui.md §6.3): true while an off-thread Omaha range count is pending (dims old count / shows "counting...").
  bool range_counting(std::string_view id) const;
  // Short time / memory note for heavy-but-allowed Omaha spots ("" for NLHE).
  std::string solve_note() const;

  // ---- Toggles: opt.add_allin, opt.dont_3bet, opt.cap_limit, calc.isomorphism, ui.same_sizes (off by default
  // since L3: Pio has no "same for both"; Copy from IP to OOP covers it), and from L3:
  //  * the street boxes' opt.add_allin.<street>.<oop|ip> and opt.dont_3bet.<street> (SpotSetup::flag);
  //  * force flop as two exclusive boxes, opt.force_flop.oop_bet and opt.force_flop.oop_check_ip_bet;
  //  * option toggles with fields (is_toggle): opt.one_size.bet.on, opt.one_size.raise.on, opt.merging.on,
  //    opt.cap.on (the betting cap's three bets fields), calc.accuracy.on, calc.max_seconds.on. A toggle is on
  //    when its fields hold a value in the document (not empty, not 0) or the user turned it on. Off writes
  //    the option's off value (one undo step) and parks the fields' texts, shown disabled; On restores them
  //    (or Pio's defaults: 3 bets per street, 10% merging, the settings' accuracy), or just enables the
  //    empty field;
  //  * ui.tree_only: Pio's "change only betting structure when loading" (window state, not in the document):
  //    loading a tree configuration (load_tree_config) then takes only its tree block.
  bool flag(std::string_view id) const;
  bool set_flag(std::string_view id, bool on);
  static bool is_toggle(std::string_view id);
  // The toggle that owns `field` ("" when none).
  static std::string_view toggle_of(std::string_view field);
  // ---- Choices: opt.force_flop, tree.syntax, calc.backend (hybrid | cpu), calc.perf (balanced |
  // background | max), calc.stop_on ("-1" = exploitability, "0" / "1" / ... = seat gain, U11).
  std::string choice(std::string_view id) const;
  bool set_choice(std::string_view id, std::string_view value);
  // U11: stop-on metric choices derived from the spot's seat list (index 0 = Exploitability, i+1 = seat i gain).
  std::vector<std::string> stop_on_options() const;
  int stop_on_index() const;
  bool set_stop_on_index(int index);
  std::string stop_on_suffix() const;  // "% of the pot exploitability" or "% of the pot OOP (BB) gain"

  // ---- Actions (each one undo step).
  bool swap_ranges();
  bool copy_sizes(int from_seat);  // Copy OOP -> IP (0) / IP -> OOP (1)
  bool clear_sizes();              // Clear all: every bet, raise and donk size box emptied
  bool set_range(int seat, const std::string& text, const std::string& label);  // validated
  bool set_board(std::span<const int32_t> cards);
  int active_seat() const { return active_seat_; }  // the range field used last (File ▸ Load Range)
  void set_active_seat(int seat) { active_seat_ = seat & 1; }

  // ---- Ranges folder (Library/Ranges, plain Pio-syntax .txt; subfolders as submenus).
  bool load_range(int seat, const std::filesystem::path& file, std::string* error = nullptr);
  // An existing file is replaced only with `replace`; otherwise nullopt with `exists` set (Save… asks first).
  // While the range editor is open on `seat`, the editor's range is saved (L4: Save Current Range).
  std::optional<std::filesystem::path> save_range(int seat, const std::filesystem::path& library_root,
                                                  const std::string& name, std::string* error = nullptr,
                                                  bool replace = false, bool* exists = nullptr);
  // The proposed name of a range file: "BB QsJh2h" (seat id and board).
  std::string proposed_range_name(int seat) const;

  // ---- Templates.
  bool apply_template(const SetupTemplate& t, std::string* error = nullptr);

  // ---- Trees folder (L3, Pio's tree-configuration folder list): a "Templates" folder with the built-in
  // setups and the bundled example spots, then the library's Trees folder as a tree (spot documents .ispot,
  // and Pio tree configuration texts .txt). Loading one replaces the setup (one undo step) or, with
  // ui.tree_only, only its tree block; "Save current parameters" writes the spot document to Trees.
  struct TreeConfig {
    enum class Kind : uint8_t { kFolder, kBuiltin, kSpot, kPioText };
    std::string title;
    int depth = 0;
    Kind kind = Kind::kFolder;
    std::filesystem::path file;  // kSpot, kPioText
    std::string template_id;     // kBuiltin: SetupTemplate::id
  };
  static std::vector<TreeConfig> tree_configs(const std::vector<SpotTemplate>& bundled,
                                              const std::filesystem::path& library_root,
                                              std::string_view variant_family = "nlhe");
  // A saved configuration (.ispot) loaded whole also brings back the stop conditions and engine settings it
  // was saved with (the parts it has); with ui.tree_only only its tree block is taken.
  bool load_tree_config(const TreeConfig& c, std::string* message = nullptr, std::vector<std::string>* log = nullptr);
  // An existing file is replaced only with `replace`; otherwise nullopt with `exists` set.
  std::optional<std::filesystem::path> save_tree_config(const std::filesystem::path& library_root,
                                                        const std::string& name, std::string* error = nullptr,
                                                        bool replace = false, bool* exists = nullptr);
  std::string proposed_config_name() const;
  // The extra lines row: "No extra lines" or "2 added, 1 removed" (tree.edits, E8).
  std::string extra_lines_text() const;
  bool has_extra_lines() const;

  // ---- Config text (gui.md §2.3 "Config text"): the spot's gs.spot/2 JSON (pretty), and Paste of a
  // gs.spot/2 / gs.spotdoc/2 JSON or Pio's tree configuration text (replaces the setup; one undo step).
  // `log` gets the Pio importer's diagnostics, one line each (also when the import fails): the shell writes
  // them to the log pane, never drops them (gui.md §2.3).
  std::string config_text() const;
  bool paste_config(const std::string& text, std::string* message = nullptr, std::vector<std::string>* log = nullptr);

  // ---- check_spot diagnostics that name no field ("warning: ..."), and every error as one line.
  const std::vector<std::string>& notes() const { return notes_; }
  std::string spr_text() const;  // "SPR 17.7"

  // ---- UA5: the rake "from structure" picker (More (iSolver); unified_app.md §3.8). A heads-up pot's cap depends on
  // how many were dealt in: choosing a structure of the rake library and the players dealt in fills Rake % and Rake
  // cap (heads_up_rake: tiers by players who saw the flop count the two in the pot; cap_tiers removed), one undo step
  // "Rake From Structure". Structure item 0 is "Choose a structure..." (none).
  void set_rake_library(const RakeLibrary* library);
  std::vector<std::string> rake_structure_items() const;
  // The structure the rake fields were filled from; 0 when none was, or the rake was changed since.
  int rake_structure() const;
  bool set_rake_structure(int index);  // fills the fields (index >= 1); false when nothing changed
  int rake_players() const { return rake_players_; }  // 2..10 (default 6)
  bool set_rake_players(int players);  // refills while a structure is chosen
  std::string rake_structure_note() const;  // what the fill means: "5%, cap 2 bb with 6 players dealt in"

  // ---- Re-reading the document after changes made elsewhere. Returns whether anything changed.
  bool sync();
  // The timer (the shell's 10 Hz poll): submits a debounced estimate. Returns whether one was submitted.
  bool tick(Clock::time_point now = Clock::now());
  const EstimateView& estimate() const { return estimate_; }
  const EstimateWorker& estimator() const { return *estimator_; }

  // ---- Board picker (gui.md §2.3 "Board": select… opens a 4 x 13 picker; click order fills the slots).
  void open_board_picker();
  bool board_picker_open() const { return picking_; }
  const std::vector<int32_t>& picked() const { return picked_; }
  void pick_card(int card);   // toggles a card (at most 5)
  void type_board(const std::string& text);  // the picker's text field
  std::vector<PickerCard> picker_cards() const;
  bool close_board_picker(bool apply);  // apply: the picked cards become the board (3-5 cards)

  // ---- Range editor sheet (gui.md §2.4; PL7d: PloRangeSheet on Omaha documents).
  bool open_sheet(int seat);
  RangeSheet* sheet() { return sheet_.get(); }
  const RangeSheet* sheet() const { return sheet_.get(); }
  PloRangeSheet* plo_sheet() { return plo_sheet_.get(); }
  const PloRangeSheet* plo_sheet() const { return plo_sheet_.get(); }
  bool has_sheet() const { return sheet_ != nullptr || plo_sheet_ != nullptr; }
  // OK (apply): the range goes into the document (one undo step); a result the range field refuses ("empty
  // range") keeps the sheet open, returns false and sets `error` / sheet_error(). Cancel: dropped.
  bool close_sheet(bool apply, std::string* error = nullptr);
  // U6: saves the editor's active preflop hand order to <library_root>/PreflopOrders/<name>.txt.
  std::optional<std::filesystem::path> save_hand_order(const std::filesystem::path& library_root,
                                                       const std::string& name, std::string* error = nullptr,
                                                       bool replace = false, bool* exists = nullptr);
  // Why the last OK was refused, while the sheet still shows that range ("" once it is edited again).
  std::string sheet_error() const;
  void touch() { ++revision_; }  // the shell changed the sheet directly (painting)

 private:
  void reload(std::string_view keep);  // `keep`: the field whose draft produced the change
  bool toggle_on(std::string_view toggle) const;
  bool toggle_in_document(std::string_view toggle) const;
  // Several fields in one undo step (spot fields chained through SpotSetup::apply; calc fields to targets).
  bool set_values(const std::string& label, const std::vector<std::pair<std::string, std::string>>& values);
  // Validates a whole new spot as Paste Config does and commits it as one undo step.
  // `extra` changes the rest of the document in the same undo step (a loaded configuration's targets).
  bool commit_checked(const std::string& spot, const std::string& label, std::string* message,
                      std::vector<std::string>* log, const std::function<void(SpotDocument&)>& extra = {});
  bool commit(std::string_view id, const std::string& label, const std::string& new_spot);
  bool commit_doc(std::string_view id, const std::string& label, const std::function<void(SpotDocument&)>& change);
  std::string calc_value(std::string_view id) const;
  FieldCheck calc_check(std::string_view id, const std::string& text) const;
  bool apply_calc(std::string_view id, const std::string& text);
  SpotDocument::Engine engine_block() const;
  void request_estimate();
  void schedule_range_count(int seat, const std::string& variant, const std::string& text,
                            const std::vector<int32_t>& board, bool immediate);
  void dispatch_range_count(int seat, Clock::time_point now);
  Field& row(std::string_view id);

  Workspace& ws_;
  Settings settings_;
  UiPoster post_;
  std::unique_ptr<EstimateWorker> estimator_;
  std::shared_ptr<QueryWorker> range_worker_;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
  struct RangeCountSlot {
    std::shared_ptr<std::atomic<uint64_t>> epoch = std::make_shared<std::atomic<uint64_t>>(0);
    uint64_t dispatched_epoch = 0;
    std::string pending_key;
    std::string cached_key;
    FieldCheck cached_check;
    bool has_cached = false;
    bool pending_debounce = false;
    bool inflight = false;
    bool show_counting = false;
    Clock::time_point dirty_at{};
    std::string variant, text;
    std::vector<int32_t> board;
  };
  std::array<RangeCountSlot, 2> range_slots_;
  std::optional<SpotSetup> setup_;
  std::vector<Field> fields_;
  std::vector<std::pair<std::string, FieldCheck>> diags_;  // check_spot, by field id
  std::vector<std::string> notes_;
  SpotDocument seen_;
  bool have_seen_ = false, seen_browse_ = false;
  std::string editing_;           // the field of the current typing burst
  bool burst_has_step_ = false;   // the burst's undo step is on top of the stack
  size_t coalesce_revision_ = 0;  // the undo stack's revision right after this burst's last step
  bool same_sizes_ = false;
  bool tree_only_ = false;
  std::vector<std::pair<std::string, std::vector<std::string>>> park_;  // toggle -> its fields' texts
  std::vector<std::string> ui_on_;                                     // toggles the user turned on
  int active_seat_ = 0;
  uint64_t revision_ = 0;
  std::string estimate_key_;
  EstimateView estimate_;
  bool has_unmapped_error_ = false;
  std::string unmapped_error_;
  std::string cap_mode_error_;
  uint64_t last_est_host_bytes_ = 0;
  uint64_t last_est_avail_bytes_ = 0;
  bool picking_ = false;
  std::vector<int32_t> picked_;
  std::unique_ptr<RangeSheet> sheet_;
  std::unique_ptr<PloRangeSheet> plo_sheet_;
  std::string sheet_error_;
  std::vector<float> sheet_error_weights_;
  std::vector<float> sheet_error_other_weights_;
  std::string plo_sheet_error_text_;
  std::string plo_sheet_error_other_text_;
  // UA5: the rake picker.
  const RakeLibrary* rake_lib_ = nullptr;
  int rake_pick_ = 0;
  int rake_players_ = 6;
  std::string rake_pick_name_;         // the structure chosen (its index moves when the library changes)
  std::optional<FlatRake> rake_fill_;  // what the fill wrote
};

}  // namespace gs::app
