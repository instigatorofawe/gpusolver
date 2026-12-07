// S2 U3: the toolkit side of Tab 1, "Tree building & calculation" (gui.md §2.3, §2.4 v0.1). One per
// DocumentWindow; the Document owns it. It binds the window's TreeState global (ui/tree/tree_state.slint)
// to the app core's TreeTabModel (src/app/tree_tab_model.hpp): fields, toggles, previews (RangeGridFeed),
// the board picker (CardPickerFeed / BoardFeed), the range editor sheet, Load ▾ / Save… over the library's
// Ranges folder, templates, Copy / Paste config, the Tree block's estimate and the state machine strip.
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

class TreeTabController {
 public:
  struct Host {
    std::function<void(const std::string&)> status;  // the status bar
    std::function<void(const std::string&)> event;   // instrumentation (gate)
    std::function<void(const std::string&)> log;     // the log pane
    std::function<void(std::string_view)> command;   // a window command (e.g. tree.copy_config)
    std::function<void()> changed;                   // the document changed here: title, menus, job view
    std::function<void()> menus;                     // the sheet's undo state moved: Edit ▸ Undo / Redo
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

 private:
  void bind();
  void push();
  void push_fields();
  void push_previews();
  void push_sheet();
  void push_picker();
  void push_estimate();
  void push_job();
  void open_load(int seat);
  void open_save(int seat);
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
  std::shared_ptr<slint::VectorModel<TreeEstimateRow>> est_rows_;
  std::shared_ptr<slint::VectorModel<slint::SharedString>> est_warnings_, notes_, templates_model_;
  std::vector<gs::app::SetupTemplate> templates_;
  std::vector<std::filesystem::path> load_files_;
  int load_seat_ = 0, save_seat_ = 0, save_rev_ = 0;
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
  // Last job-strip values pushed to TreeState, so TreeTabController::tick() skips unchanged writes.
  int last_job_phase_ = -2;
  std::string last_job_text_;
  bool last_can_build_ = false;
  bool have_job_pushed_ = false;
};

}  // namespace isolver
