// C3' app core: display data of the solution-file sheets of a Spot window (gui.md §2.2, §3.7, §3.8; U4a).
//
// * Save Solution… (⌥⌘S) first shows a sheet: what is saved (Standard in v0.1: the average strategies,
//   16-bit; Full arrives in v0.2), the solve it comes from, where it goes; Save… then asks for the file.
// * A browse-mode window (an opened .isol) shows the file's facts while it opens and after: the spot, the
//   solve's iterations and exploitability, the memory the open needs ("Opening needs 1.72 GB"; v0.1 rebuilds
//   the solver, so a full arena) and whether it fits.
// Formatting only (NumberFormat); the shell draws the rows.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "app/solution_loader.hpp"
#include "app/workspace.hpp"

namespace gs::app {

struct SheetRow {
  std::string label, value;
};

struct SaveSolutionSheet {
  struct Mode {
    std::string name;     // "Standard"
    std::string detail;   // "Strategies (16-bit). Opens for browsing; ..."
    bool available = false;
    bool selected = false;
    gs::api::SaveMode mode = gs::api::SaveMode::kStandard;
  };
  std::string title = "Save Solution";
  std::string message;           // "Save the solve of “S3_QsJh2h”"
  std::vector<SheetRow> rows;    // Solve, Exploitability, Elapsed, Backend, Folder
  std::vector<Mode> modes;       // save_solution_modes(): Standard, Full, ...
  std::string note;              // what the user can do with the file afterwards
  bool can_save = false;         // Workspace::can("file.save_solution") and no save running
};
// L4 / U5: the save modes in sheet order (Standard, Full, No rivers (small), No turns (very small)) with their
// availability in this build. `supported_mask` restricts modes (e.g. a loaded Standard solution cannot save Full).
// Settings ▸ Files lists the same names.
// `node_locking`: the Full description mentions locking only when the engine can lock; `unavailable_full`: why
// Full is greyed out when `supported_mask` leaves it out.
std::vector<SaveSolutionSheet::Mode> save_solution_modes(
    uint32_t supported_mask = ~0u, gs::api::SaveMode default_mode = gs::api::SaveMode::kStandard,
    bool node_locking = true,
    const std::string& unavailable_full = "Not available for this opened Standard solution (no regrets stored).");
// `folder`: where the file dialog will start (the library's Solutions folder).
SaveSolutionSheet save_solution_sheet(const Workspace& w, const std::filesystem::path& folder);

struct OpenSolutionInfo {
  std::string title;              // "S3_QsJh2h.isol"
  std::string phase;              // "Reading the header…", "Opening (browse-only)…", "Open", …
  std::vector<SheetRow> rows;     // Spot, Board, Pot, Stacks, Solved, Exploitability, Backend, Saved
  std::string memory;             // "Opening needs 1.02 GB of memory (browse-only)"
  bool fits = true;               // the probe's browse_fits_ram (or fits_ram)
  bool busy = false;              // probing or opening
  bool failed = false;
  bool resumable = false;         // Full save: Continue Solving is available
  std::string error;              // the failure, for the overlay
};
OpenSolutionInfo open_solution_info(const SolutionLoader& l);

// The browse-mode banner over the browser: "S3_QsJh2h.isol · read-only · it 370 · 0.29% pot".
std::string browse_banner(const SolutionLoader& l);

}  // namespace gs::app
