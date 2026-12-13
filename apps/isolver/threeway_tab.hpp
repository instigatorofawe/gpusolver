// UA4: the toolkit side of a 3-way postflop document (docs/design/ua4.md): the "3-way Postflop Setup and
// Calculations" tab (ui/threeway_tab.slint) over the app core's gs::app::ThreeWayTabModel. One per DocumentWindow of
// a 3-way document, in place of the HU TreeTabController: it owns the window's TreeState (fields, choices, the job
// strip, the log) and ThreeWayState. UI thread only.
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "app.h"
#include "app/three_way.hpp"

namespace isolver {

class App;

// TreeState.control-probes slots of the 3-way tab (ui/threeway_tab.slint): 530..549 (TreeTabController uses 0..299,
// the preflop tab 300..499, U6's range editor 500..518).
namespace tw_slot {
enum : int {
  kBuild = 530,
  kGo = 531,
  kStop = 532,
  kAbstraction = 533,
  kMode = 534,
  kPerf = 535,
  kRunDetails = 536,
  kEngine = 537,
  kStorage = 538,
  kIsomorphism = 539,
};
}  // namespace tw_slot

class ThreeWayTabController {
 public:
  struct Host {
    std::function<void(const std::string&)> status;
    std::function<void(const std::string&)> event;
    std::function<void()> changed;  // the document changed here: title, menus, job view
  };
  ThreeWayTabController(App& app, gs::app::Workspace& ws, DocumentWindow& window, Host host);
  ~ThreeWayTabController();
  ThreeWayTabController(const ThreeWayTabController&) = delete;
  ThreeWayTabController& operator=(const ThreeWayTabController&) = delete;

  bool command(std::string_view id);  // first refusal: tree.build while a field is invalid
  void refresh();                      // after any command or document change
  void tick();                         // the window's poll timer
  void detach();

  gs::app::ThreeWayTabModel& model() { return *model_; }

 private:
  void bind();
  void push();
  void push_job();
  void push_abstraction_state(bool now);
  void status(const std::string& s) { if (host_.status) host_.status(s); }
  void event(const std::string& e) { if (host_.event) host_.event(e); }

  gs::app::Workspace* ws_;
  DocumentWindow& window_;
  Host host_;
  std::unique_ptr<gs::app::ThreeWayTabModel> model_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  std::shared_ptr<slint::VectorModel<TreeFieldData>> fields_;
  std::shared_ptr<slint::VectorModel<TreeProbe>> control_probes_, field_probes_;
  uint64_t pushed_ = ~uint64_t(0);
  std::chrono::steady_clock::time_point abs_checked_{};
  size_t doc_rev_ = ~size_t(0);
  bool doc_edited_ = false;
  int probe_epoch_ = 0;
};

}  // namespace isolver
