// S2 U3, L3: the toolkit side of the "Postflop Tree Building and Calculations" tab (gui.md §2.3, §2.4 v0.1).
// One per DocumentWindow; the Document owns it. It binds the window's TreeState global
// (ui/tree/tree_state.slint) to the app core's TreeTabModel (src/app/tree_tab_model.hpp): fields, toggles,
// the seat rows and street boxes (built from the setup's seat and street lists), previews (RangeGridFeed),
// the board picker (CardPickerFeed / BoardFeed), the range editor sheet, Load ▾ / Save… over the library's
// Ranges folder, the Trees folder list with Save current parameters, Copy / Paste config, the estimate (and
// its Estimate tree size sheet), the job's state text, the exploitability line and the log of the right
// column (the window's log model, shared).
//
// Commands it takes first (Document::command gives it first refusal): file.save_range_as, file.range:N
// (into the active range field, or into the sheet when it is open), edit.undo / edit.redo while the sheet
// is open (the sheet's own stack, D29; menu_state() enables and titles the items from it), tree.paste_config (JSON or Pio text), and tree.build while a field
// holds an invalid text (blocked, with the reason). UI thread only.
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "app.h"
#include "app/tree_tab_model.hpp"
#include "component_adapters.hpp"
#include "menus.hpp"

namespace isolver {

class App;

// TreeState.control-probes slots (ui/tree_tab.slint lists the same numbers): the gate's handles on the tab's
// controls, each written by the control itself (TreeProbeSlot) wherever a repeated row put it.
namespace tree_slot {
enum : int {
  kBuild = 0, kEstimate = 1, kGo = 2, kStop = 3, kCalc = 4, kBoardSelect = 5, kSwap = 6, kCopyConfig = 7,
  kPaste = 8, kCopyJson = 9, kClearAll = 10, kTreeOnly = 11, kSizesHelp = 12, kCopyDown = 13, kCopyUp = 14,
  kPreview = 15, kMerging = 16, kMergingHelp = 17, kCap = 18, kCapNl = 19, kCapLimit = 20, kForceOopBet = 21,
  kForceOopCheck = 22, kOneBet = 23, kOneRaise = 24, kExtraEdit = 25, kMore = 26, kEditor = 27, kSaveConfig = 28,
  kConfigList = 29, kAccuracy = 30, kMaxSeconds = 31, kBackend = 32, kProfile = 33, kIsomorphism = 34,
  kClearLog = 35, kCopyLog = 36, kEstimateOk = 37, kConfigName = 38, kConfigSave = 39, kConfigCancel = 40,
  kHelpClose = 41, kRunDetails = 42, kStopOn = 43,
  // PL7a: Omaha Game / Limit rows and SRP-flop turn-root action (free tree range 44..49).
  kGameVariant = 44, kLimitPl = 45, kLimitNl = 46, kMakeTurnRoot = 47,
  kSeat0 = 50,     // + 4 seat + {0 Edit…, 1 Load ▾, 2 Save…, 3 thumbnail}
  kBox0 = 100,     // + 2 box + {0 Add allin, 1 Don't 3-bet}; boxes row by row (IP's row first)
  kConfig0 = 200,  // + Trees list row
  // Slots 300..499 are reserved for MC7's PreflopTabController / SpotSelector (pf_slot in preflop_tab.hpp).
  // U6 range editor controls (500..518, disjoint from pf_slot):
  kSheetPresets = 500, kSheetArithAdd = 501, kSheetArithSub = 502, kSheetArithMax = 503, kSheetArithMin = 504,
  kSheetSwap = 505, kSheetFromTo = 506, kSheetTopPlus = 507, kSheetTopMinus = 508, kSheetTopToField = 509,
  kSheetTopFromField = 510, kSheetMenuOrders = 511, kSheetMenuArith = 512, kSheetTilesPin = 513,
  kSheetTilesLock = 514, kSheetOrdersList = 515, kSheetSuitsBox = 516, kSheetTilesBox = 517,
  kSheetSuitsReset = 518,
  kCount = 550,
};
}  // namespace tree_slot

// A probed rectangle of the tab in window coordinates (logical px); x < 0 = never reported.
struct TreeProbeRect {
  float x = -1, y = -1, w = 0, h = 0;
  float cx() const { return x + w / 2; }
  float cy() const { return y + h / 2; }
};
// TreeState.control-probes[slot], or field-probes[slot] (a setup field's text box) when `field`.
TreeProbeRect tree_probe_rect(const TreeState& g, int slot, bool field = false);
// The gate, e2e and perf runs turn the probes on before any window opens (TreeState.probes-on); in normal use
// the tab's controls do not report their rectangles.
void set_tree_probes_enabled(bool on);
bool tree_probes_enabled();  // MC7: the preflop tab reports through the same probes

class TreeTabController {
 public:
  struct Host {
    std::function<void(const std::string&)> status;  // the status bar
    std::function<void(const std::string&)> event;   // instrumentation (gate)
    std::function<void(const std::string&)> log;     // the log pane
    std::function<void(std::string_view)> command;   // a window command (e.g. tree.copy_config)
    std::function<void()> changed;                   // the document changed here: title, menus, job view
    std::function<void()> menus;                     // the sheet's undo state moved: Edit ▸ Undo / Redo
    std::function<void()> covered;                   // a sheet or picker opened: Document::drop_hover
  };
  TreeTabController(App& app, gs::app::Workspace& ws, DocumentWindow& window, Host host);
  ~TreeTabController();
  TreeTabController(const TreeTabController&) = delete;
  TreeTabController& operator=(const TreeTabController&) = delete;

  // First refusal on a window command; true when handled here.
  bool command(std::string_view id);
  // Menu items Tab 1 answers for (Document::menu_state asks last): while the range editor sheet is open,
  // Edit ▸ Undo / Redo are the sheet's (enabled and titled from its own stack, D29), so ⌘Z reaches the
  // sheet even when the document has nothing to undo.
  void menu_state(std::string_view id, MenuState& m) const;
  // After any command or document change: re-read the document and redraw what moved.
  void refresh();
  void tick();             // the window's poll timer
  void apply_settings();   // Settings changed (four-colour deck, solver defaults)
  void detach();           // the window is closing: the Workspace goes away

  gs::app::TreeTabModel& model() { return *model_; }
  const std::vector<std::filesystem::path>& load_files() const { return load_files_; }  // Load ▾ rows
  const std::vector<gs::app::TreeTabModel::TreeConfig>& configs() const { return configs_; }  // Trees list rows
  // The Trees folder may have changed (a save in any window, a file added in the Finder, the library
  // location): rescanned on a save, on App::reload_library, on Settings and whenever the tab is shown.
  void reload_configs();

 private:
  void bind();
  void push();
  void push_fields();
  void push_previews();
  void push_sheet();
  void push_plo_sheet(const gs::app::PloRangeSheet& s);
  void push_sheet_tiles();  // L4 + U6: the editor's combo tiles (hovered or pinned class)
  void push_sheet_menus(const gs::app::RangeSheet& s);  // L4 + U6: the editor's pull-down menus & presets
  void fill_range_list();       // the Ranges folder into load-nodes (Load ▾ and the editor's list)
  void fill_hand_order_list();  // U6: Built-in + Library/PreflopOrders into sheet-hand-orders
  void push_picker();
  void push_estimate();
  void push_job();
  void push_layout();  // seats and street boxes
  void open_load(int seat);
  void open_config_save();
  void open_save(int seat);
  void open_save_order();  // U6: Save Current Preflop Order…
  void action(const std::string& id);
  void status(const std::string& s) { if (host_.status) host_.status(s); }
  void event(const std::string& e) { if (host_.event) host_.event(e); }

  App& app_;
  gs::app::Workspace* ws_;
  DocumentWindow& window_;
  Host host_;
  std::unique_ptr<gs::app::TreeTabModel> model_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

  std::shared_ptr<slint::VectorModel<TreeFieldData>> fields_;
  pk::RangeGridFeed oop_grid_, ip_grid_, sheet_grid_;
  pk::BoardFeed board_;
  pk::CardPickerFeed picker_;
  std::shared_ptr<slint::VectorModel<TreeRangeNode>> load_nodes_;
  std::shared_ptr<slint::VectorModel<TreeComboTile>> sheet_tiles_;
  std::shared_ptr<slint::VectorModel<SheetMenu>> sheet_menus_;
  std::shared_ptr<slint::VectorModel<SheetMenuItem>> sheet_presets_;
  std::shared_ptr<slint::VectorModel<bool>> sheet_suit_on_;
  std::shared_ptr<slint::VectorModel<int>> sheet_locked_cells_;
  std::shared_ptr<slint::VectorModel<SheetHandOrderRow>> sheet_hand_orders_;
  std::shared_ptr<slint::VectorModel<PloSheetSuitChip>> sheet_plo_suit_chips_;
  std::shared_ptr<slint::VectorModel<PloSheetClassRow>> sheet_plo_classes_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> sheet_plo_rankings_;
  std::vector<gs::app::HandOrderEntry> hand_orders_;
  std::string sheet_menus_key_;
  int sheet_hover_ = -1;  // the class the editor's pointer is over (its combo tiles), -1 = none
  bool save_is_order_ = false;  // SaveRange modal is saving a preflop hand order rather than a range
  std::shared_ptr<slint::VectorModel<TreeEstimateRow>> est_rows_;
  std::shared_ptr<slint::VectorModel<TreeSeat>> seats_;
  std::shared_ptr<slint::VectorModel<TreeSizeRow>> size_rows_;
  std::vector<std::shared_ptr<slint::VectorModel<TreeSizeBox>>> size_boxes_;  // one per row
  std::shared_ptr<slint::VectorModel<TreeConfigRow>> configs_model_;
  std::shared_ptr<slint::VectorModel<TreeProbe>> field_probes_, control_probes_;
  std::vector<gs::app::TreeTabModel::TreeConfig> configs_;
  std::string config_confirm_name_;  // Save current parameters found this name taken: the next Save replaces it
  uint64_t config_selected_rev_ = 0;  // the model's revision when the marked Trees row was loaded
  bool shown_ = false;                // the tab was on screen at the last tick
  std::shared_ptr<slint::VectorModel<slint::SharedString>> est_warnings_, notes_, stop_on_options_, variant_options_;
  std::vector<std::filesystem::path> load_files_;
  int load_seat_ = 0, save_seat_ = 0, save_rev_ = 0, config_save_rev_ = 0, probe_epoch_ = 0;
  uint64_t pushed_ = ~uint64_t(0);
  std::string preview_key_[2];
  std::string picker_typed_;
  std::string save_confirm_name_;  // Save… found this name taken: the next Save with it replaces the file
  int sheet_text_rev_ = 0;
  uint32_t sheet_seen_rev_ = ~0u;
  bool sheet_was_open_ = false;
  std::string sheet_menu_key_;  // the sheet's undo / redo state the menus last showed
  size_t doc_rev_ = ~size_t(0);
  bool doc_edited_ = false;
};

}  // namespace isolver
