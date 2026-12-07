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
    // L4: the reference product's save that does the same, shown in brackets after the name (a nominative
    // compatibility label, ui_layout_plan.md §3.7); "" when there is none.
    std::string pio;
    bool available = false;
    bool selected = false;
  };
  std::string title = "Save Solution";
  std::string message;           // "Save the solve of “S3_QsJh2h”"
  std::vector<SheetRow> rows;    // Solve, Exploitability, Elapsed, Backend, Folder
  std::vector<Mode> modes;       // save_solution_modes(): Standard (selected), Full, No rivers / No turns
  std::string note;              // what the user can do with the file afterwards
  bool can_save = false;         // Workspace::can("file.save_solution") and no save running
};
// L4: the save modes in sheet order (Standard, Full, No rivers / No turns) with their availability in this
// version; Standard is the selected default. Settings ▸ Files lists the same titles.
std::vector<SaveSolutionSheet::Mode> save_solution_modes();
// "Full (Pio: full save)": the name and, where there is one, the reference product's equivalent in brackets.
std::string save_mode_title(const SaveSolutionSheet::Mode& m);
// `folder`: where the file dialog will start (the library's Solutions folder).
SaveSolutionSheet save_solution_sheet(const Workspace& w, const std::filesystem::path& folder);

struct OpenSolutionInfo {
  std::string title;              // "S3_QsJh2h.isol"
  std::string phase;              // "Reading the header…", "Opening (rebuilding the solver)…", "Open", …
  std::vector<SheetRow> rows;     // Spot, Board, Pot, Stacks, Solved, Exploitability, Backend, Saved
  std::string memory;             // "Opening needs 1.72 GB of memory (the solver is rebuilt)"
  bool fits = true;               // the probe's fits_ram
  bool busy = false;              // probing or opening
  bool failed = false;
  std::string error;              // the failure, for the overlay
};
OpenSolutionInfo open_solution_info(const SolutionLoader& l);

// The browse-mode banner over the browser: "S3_QsJh2h.isol · read-only · it 370 · 0.29% pot".
std::string browse_banner(const SolutionLoader& l);

}  // namespace gs::app
