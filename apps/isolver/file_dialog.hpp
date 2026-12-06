// File dialogs for Open / Save / Save As / Choose Folder (gui.md R3.4 "S1 inputs from S0": Slint 1.19 has
// no file dialog). One small interface, one implementation per platform:
//
//   macOS    NSOpenPanel / NSSavePanel as a sheet on the document window (file_dialog_mac.mm)
//   Linux    zenity (GNOME) or kdialog (KDE) run on a helper thread (file_dialog_linux.cpp); the
//            xdg-desktop-portal over D-Bus is not implemented yet (docs/design/gui_s1_shell.md)
//   Windows  not yet: IFileDialog in a file_dialog_win.cpp later (P5)
//   any      the in-app path dialog (ui/path_dialog.slint), the fallback when nothing native is found
//
// Every implementation is asynchronous: run() returns at once and `done` is called exactly once on the
// Slint event-loop thread, with the chosen path or nullopt (cancelled / failed).
#pragma once

#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace slint {
class Window;
}
class PathDialog;  // ui/path_dialog.slint (generated app.h)

namespace isolver {

struct FileFilter {
  std::string name;                     // "iSolver documents"
  std::vector<std::string> extensions;  // without dots: {"ispot", "isol"}
};

enum class DialogKind { kOpen, kSave, kFolder };

struct DialogRequest {
  DialogKind kind = DialogKind::kOpen;
  std::string title;                  // "Open", "Save Spot As"
  std::filesystem::path directory;    // initial directory (created if missing for kSave)
  std::string file_name;              // kSave: suggested name ("S3 QsJh2h.ispot")
  std::vector<FileFilter> filters;    // empty = any file
  const slint::Window* parent = nullptr;  // the document window (macOS: the sheet's parent)
};

using DialogDone = std::function<void(std::optional<std::filesystem::path>)>;

class FileDialogs {
 public:
  virtual ~FileDialogs() = default;
  virtual std::string_view name() const = 0;  // "macOS panels", "zenity", "in-app", "scripted"
  virtual void run(const DialogRequest& r, DialogDone done) = 0;
};

// `preference`: "auto" (native when available, else in-app), "native", "inapp", "zenity", "kdialog".
// The ISOLVER_FILE_DIALOG environment variable overrides "auto".
std::unique_ptr<FileDialogs> make_file_dialogs(std::string_view preference = "auto");
std::unique_ptr<FileDialogs> make_inapp_dialogs();
// Platform implementation or nullptr (file_dialog_mac.mm / file_dialog_linux.cpp / none).
std::unique_ptr<FileDialogs> make_native_dialogs(std::string_view which = "");
// For the gate: answers the queued paths in order (nullopt = cancel); records every request.
class ScriptedDialogs : public FileDialogs {
 public:
  std::string_view name() const override { return "scripted"; }
  void run(const DialogRequest& r, DialogDone done) override;
  std::deque<std::optional<std::filesystem::path>> answers;
  std::vector<DialogRequest> requests;
};

// The gate: called with each in-app dialog right after it is shown (nullptr function: none).
void set_inapp_dialog_observer(std::function<void(PathDialog&)> f);
// The App: called with each in-app dialog before it is shown (its app-wide menu bar on macOS).
void set_inapp_dialog_setup(std::function<void(PathDialog&)> f);

// Appends the default extension of the first filter when `p` has none (Save dialogs that do not).
std::filesystem::path with_default_extension(std::filesystem::path p, const std::vector<FileFilter>& filters);
// Whether `p` matches one of the filters (any file when there are none).
bool matches_filters(const std::filesystem::path& p, const std::vector<FileFilter>& filters);

}  // namespace isolver
