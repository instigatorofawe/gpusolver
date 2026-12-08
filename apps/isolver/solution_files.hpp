// S2 U4a: the solution-file panels of one document window, toolkit side (gui.md §2.2, §3.7, §3.8):
// * File ▸ Save Solution… shows the Save Solution sheet first (gs::app::save_solution_sheet: Standard in
//   v0.1, the solve, the folder); Save… performs file.save_solution (the Workspace then asks for the path,
//   Document::ask_path); Cancel / Escape close it. The close guard's Save… goes straight to the file dialog.
// * Browse mode (an opened .isol): the open panel while the loader works (the probe's facts, the memory
//   line), then the banner with Edit Spot as New (gs::app::open_solution_info / browse_banner).
// Writes the BrowserNav global (ui/browser/nav_state.slint). Runs on the Slint event-loop thread.
#pragma once

#include <vector>

#include "app.h"
#include "gpusolver/api/types.hpp"

namespace isolver {

class Document;

class SolutionFilesController {
 public:
  explicit SolutionFilesController(Document& doc);
  ~SolutionFilesController();  // unbinds its BrowserNav callbacks
  SolutionFilesController(const SolutionFilesController&) = delete;
  SolutionFilesController& operator=(const SolutionFilesController&) = delete;

  bool show_save_sheet();  // File ▸ Save Solution…; false when nothing can be saved
  bool sheet_open() const;
  void select_mode(int index);
  void accept();           // Save…
  void cancel();
  void apply_browse();     // the loader changed (and once at the start)

 private:
  Document& doc_;
  std::vector<gs::api::SaveMode> save_modes_;
  std::vector<bool> save_available_;
};

}  // namespace isolver
