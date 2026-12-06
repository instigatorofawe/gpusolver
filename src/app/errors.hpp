// C3' app core: error codes and their user-facing text (gui.md §3.5 "Errors": shown inline at the field
// (JSON pointer), in the status bar for navigation, in the log for solve failures; modal alerts only for
// data loss). Port of SolverError.swift (b845c16); the code spelling is the shared fixtures' one.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "gpusolver/api/types.hpp"

namespace gs::app {

std::string_view code_name(gs::api::Code c);  // "invalid_argument", ... (tests/fixtures spelling)
std::optional<gs::api::Code> code_from_name(std::string_view name);
std::string_view code_title(gs::api::Code c);  // "Invalid argument", "Out of memory", ...

// One line for the status bar or an alert: the engine's message, or the code's title when it has none,
// with the location appended ("Invalid argument at /start/board: card repeated"). "" for kOk.
std::string describe(const gs::api::Status& s);

// Where an error is shown (gui.md §3.5).
enum class ErrorSite : uint8_t { kStatusBar, kLog, kField, kAlert };

// The last error a model reports, with what it was doing ("Save Solution", "Open", "Build").
struct AppError {
  gs::api::Status status;
  std::string action;
  ErrorSite site = ErrorSite::kStatusBar;
  uint64_t serial = 0;  // increases with every report: the UI shows a new error once
  bool empty() const { return status.ok(); }
  std::string text() const;  // "Save Solution: cannot write /x.isol"
};

}  // namespace gs::app
