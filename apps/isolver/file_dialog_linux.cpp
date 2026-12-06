// Linux file dialogs through zenity (GNOME, also common elsewhere) or kdialog (KDE) (file_dialog.hpp).
// The tool runs on a helper thread (popen); the answer is posted back with slint::invoke_from_event_loop,
// so the event loop never blocks. Without either tool make_native_dialogs returns nullptr and the app uses
// the in-app path dialog. The xdg-desktop-portal (org.freedesktop.portal.FileChooser over D-Bus) would
// be the first choice on modern desktops; it is not implemented yet (docs/design/gui_s1_shell.md).
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "app.h"
#include "file_dialog.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;

std::string find_program(const std::string& name) {
  const char* path = std::getenv("PATH");
  if (!path) return {};
  std::string p(path);
  size_t start = 0;
  while (start <= p.size()) {
    const size_t end = p.find(':', start);
    const std::string dir = p.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!dir.empty()) {
      const std::string f = dir + "/" + name;
      if (::access(f.c_str(), X_OK) == 0) return f;
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return {};
}

// Single-quoted for /bin/sh.
std::string q(const std::string& s) {
  std::string out = "'";
  for (char c : s) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
  return out + "'";
}

class ToolDialogs final : public FileDialogs {
 public:
  ToolDialogs(std::string tool, std::string program) : tool_(std::move(tool)), program_(std::move(program)) {}
  std::string_view name() const override { return tool_; }

  void run(const DialogRequest& r, DialogDone done) override {
    std::error_code ec;
    if (r.kind == DialogKind::kSave && !r.directory.empty()) fs::create_directories(r.directory, ec);
    const std::string cmd = command(r) + " 2>/dev/null";
    std::thread([cmd, done = std::move(done), filters = r.filters, kind = r.kind]() mutable {
      std::optional<fs::path> result;
      if (FILE* f = ::popen(cmd.c_str(), "r")) {
        std::string out;
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        const int status = ::pclose(f);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        if (status == 0 && !out.empty()) {
          fs::path p(out);
          if (kind == DialogKind::kSave) p = with_default_extension(p, filters);
          result = p;
        }
      }
      slint::invoke_from_event_loop([done = std::move(done), result] { done(result); });
    }).detach();
  }

 private:
  std::string command(const DialogRequest& r) const {
    const fs::path start = r.kind == DialogKind::kSave && !r.file_name.empty() ? r.directory / r.file_name
                                                                                : r.directory;
    std::string c = q(program_);
    if (tool_ == "zenity") {
      c += " --file-selection";
      if (!r.title.empty()) c += " --title=" + q(r.title);
      if (r.kind == DialogKind::kSave) c += " --save --confirm-overwrite";
      if (r.kind == DialogKind::kFolder) c += " --directory";
      if (!start.empty()) c += " --filename=" + q(start.string() + (r.kind == DialogKind::kSave ? "" : "/"));
      for (const auto& f : r.filters) {
        std::string pat;
        for (const auto& e : f.extensions) pat += " *." + e;
        c += " --file-filter=" + q(f.name + " |" + pat);
      }
      return c;
    }
    // kdialog
    std::string filter;
    for (const auto& f : r.filters) {
      std::string pat;
      for (const auto& e : f.extensions) pat += (pat.empty() ? "*." : " *.") + e;
      filter += (filter.empty() ? "" : "\n") + f.name + " (" + pat + ")";
    }
    if (r.kind == DialogKind::kFolder)
      c += " --getexistingdirectory " + q(start.string());
    else
      c += std::string(r.kind == DialogKind::kSave ? " --getsavefilename " : " --getopenfilename ") +
           q(start.string()) + (filter.empty() ? "" : " " + q(filter));
    if (!r.title.empty()) c += " --title " + q(r.title);
    return c;
  }

  std::string tool_, program_;
};

}  // namespace

std::unique_ptr<FileDialogs> make_native_dialogs(std::string_view which) {
  if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) return nullptr;
  for (const char* tool : {"zenity", "kdialog"}) {
    if (!which.empty() && which != "native" && which != tool) continue;
    if (std::string p = find_program(tool); !p.empty()) return std::make_unique<ToolDialogs>(tool, p);
  }
  return nullptr;
}

}  // namespace isolver
