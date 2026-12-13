// MC7: the toolkit side of a preflop document (docs/design/mc7.md): the "Preflop Setup and Calculations" tab
// (ui/preflop_tab.slint) over the app core's PreflopTabModel, and the Browser's spot selector
// (ui/preflop/spot_selector.slint) over gs::app::build_seat_strip / preflop_spot_list. One per DocumentWindow
// of a preflop document, in place of the HU TreeTabController: it owns the window's TreeState (fields,
// choices, flags, the job strip, the log) and PreflopState. UI thread only; the spot list is walked on a
// helper thread (Solution::line blocks) and posted back.
#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "app.h"
#include "app/preflop_tab_model.hpp"
#include "app/spot_selector.hpp"
#include "menus.hpp"

namespace isolver {

class App;

// TreeState.control-probes slots of the preflop tab and the spot selector (ui/preflop_tab.slint,
// ui/preflop/spot_selector.slint): 300..499. TreeTabController uses 0..299 and U6's range editor 500..518.
namespace pf_slot {
enum : int {
  kBuild = 300, kGo = 301, kStop = 302, kPresetList = 303, kSeats = 304, kProfile = 305, kRake = 306,
  kOpenLimps = 307, kMode = 308, kPerf = 309,
  kPreset0 = 310,  // + preset row (< 40)
  kRunDetails = 342,
  kStopOn = 343,   // MC18: the Node locks section's Stop on choice
  kSpots = 390,    // Spots ▾
  kPostflop = 391,  // MC7b: the "Play postflop" flag
  // UA1: the flop picker's Random flop / Last flop (nav_card_picker.slint), the strip's flop root row.
  kPickRandomFlop = 392, kPickLastFlop = 393, kChooseFlop = 394, kRandomFlop = 395, kFindAbstraction = 396,
  kAbstraction = 397,  // UA3: the Postflop section's abstraction preset
  kBuildAbstraction = 398,  // UA7: the strip's "Build abstraction…" (browse, file missing)
  kAbsBuild = 380, kAbsFind = 381, kAbsCancel = 382, kAbsManage = 383,  // UA7: the Postflop section's buttons
  kCappedRaises = 384,  // MC20b: the "Third player" choice (tree.capped_raises)
  kMaxPostflop = 385,   // tree.max_postflop_players (2 heads-up only, 3 allow 3-way pots)
  kChip0 = 400,    // + chip
  kSpot0 = 440,    // + Spots row (< 60)
};
}  // namespace pf_slot

class PreflopTabController {
 public:
  struct Host {
    std::function<void(const std::string&)> status;
    std::function<void(const std::string&)> event;
    std::function<void(std::string_view)> command;  // a window command (view.data:…, view.tab.browser)
    std::function<void()> changed;                  // the document changed here: title, menus, job view
  };
  PreflopTabController(App& app, gs::app::Workspace& ws, DocumentWindow& window, Host host);
  ~PreflopTabController();
  PreflopTabController(const PreflopTabController&) = delete;
  PreflopTabController& operator=(const PreflopTabController&) = delete;

  bool command(std::string_view id);  // first refusal: tree.build while a field is invalid
  void refresh();                      // after any command or document change
  void tick();                         // the window's poll timer
  void apply_browser();                // a snapshot or view change: the seat strip
  void detach();

  gs::app::PreflopTabModel& model() { return *model_; }
  const gs::app::SeatStrip& strip() const { return strip_; }
  const gs::app::FlopRootPanel& flop_panel() const { return flop_panel_; }  // UA1: the flop root row shown
  const std::vector<gs::app::SpotEntry>& spots() const { return spots_; }
  bool spots_ready() const { return spots_for_ != nullptr && !walking_; }
  void open_spots(bool open);
  void choose_spot(size_t index);  // index into spots()
  void click_seat(size_t chip);
  // UA5: the Rake choice again (the library changed, or the rake editor closed: the choice leaves Custom...).
  void push_rake();
  // UA7: the abstraction's state line and buttons now (a delete, a build that ended, an import).
  void push_abstraction() { push_abstraction_state(true); }

 private:
  void bind();
  void push();
  void push_job();
  void push_abstraction_state(bool now);  // UA3
  bool solution_spec_known() const;       // UA7
  void push_spots();
  void ask_prompt();  // MC21b: the model's prompt as a dialog
  void start_walk();
  void stop_walk();
  void status(const std::string& s) { if (host_.status) host_.status(s); }
  void event(const std::string& e) { if (host_.event) host_.event(e); }

  App& app_;
  gs::app::Workspace* ws_;
  DocumentWindow& window_;
  Host host_;
  std::unique_ptr<gs::app::PreflopTabModel> model_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  std::shared_ptr<slint::VectorModel<TreeFieldData>> fields_;
  std::shared_ptr<slint::VectorModel<TreeProbe>> control_probes_, field_probes_;
  uint64_t pushed_ = ~uint64_t(0);
  std::chrono::steady_clock::time_point abs_checked_{};  // UA3: when the abstraction state was last read
  uint64_t abs_builds_rev_ = 0;  // UA7
  size_t doc_rev_ = ~size_t(0);
  bool doc_edited_ = false;
  int probe_epoch_ = 0;
  std::string strip_key_;
  gs::app::SeatStrip strip_;
  gs::app::FlopRootPanel flop_panel_;
  // The spot list: walked once per solution (the tree's shape does not change while it solves).
  std::vector<gs::app::SpotEntry> spots_;
  const void* spots_for_ = nullptr;   // the solution the list belongs to
  bool walking_ = false, spots_open_ = false;
  bool asking_ = false;  // MC21b: a prompt's dialog is open
  std::shared_ptr<std::atomic<bool>> cancel_;
  std::thread walker_;
  std::string spots_shown_key_;
};

}  // namespace isolver
