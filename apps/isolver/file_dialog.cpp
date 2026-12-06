// File dialog factory, the in-app path dialog and the scripted dialog of the gate (file_dialog.hpp).
#include "file_dialog.hpp"

#include <algorithm>
#include <cstdlib>
#include <system_error>

#include "app.h"
#include "app/paths.hpp"

namespace isolver {

namespace fs = std::filesystem;

namespace {

std::string lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string filter_text(const std::vector<FileFilter>& filters) {
  if (filters.empty()) return "All files";
  std::string t;
  for (const auto& f : filters) {
    if (!t.empty()) t += "; ";
    t += f.name + " (";
    for (size_t i = 0; i < f.extensions.size(); ++i) t += (i ? ", *." : "*.") + f.extensions[i];
    t += ")";
  }
  return t;
}

fs::path start_dir(const fs::path& d) {
  std::error_code ec;
  if (!d.empty() && fs::is_directory(d, ec)) return d;
  if (auto h = gs::app::home_dir()) return *h;
  return fs::current_path(ec);
}

std::string size_text(uintmax_t b) {
  char buf[32];
  if (b >= 1000000000)
    std::snprintf(buf, sizeof buf, "%.1f GB", double(b) / 1e9);
  else if (b >= 1000000)
    std::snprintf(buf, sizeof buf, "%.1f MB", double(b) / 1e6);
  else if (b >= 1000)
    std::snprintf(buf, sizeof buf, "%.1f kB", double(b) / 1e3);
  else
    std::snprintf(buf, sizeof buf, "%u B", unsigned(b));
  return buf;
}

std::function<void(PathDialog&)>& observer() {
  static std::function<void(PathDialog&)> f;
  return f;
}
std::function<void(PathDialog&)>& setup() {
  static std::function<void(PathDialog&)> f;
  return f;
}

// One open in-app dialog. Owned by InAppDialogs::open_ until it finishes (the component's callbacks
// hold only a raw pointer, so there is no ownership cycle).
struct InAppState {
  slint::ComponentHandle<PathDialog> win = PathDialog::create();
  DialogRequest req;
  DialogDone done;
  fs::path dir;
  std::vector<fs::path> paths;  // entries, parallel to the model
  std::string confirm_overwrite;
  bool finished = false;
};

class InAppDialogs final : public FileDialogs {
 public:
  std::string_view name() const override { return "in-app"; }
  void run(const DialogRequest& r, DialogDone done) override {
    auto st = std::make_unique<InAppState>();
    InAppState* s = st.get();
    s->req = r;
    s->done = std::move(done);
    s->dir = start_dir(r.directory);
    auto& w = *s->win;
    w.set_dialog_title(slint::SharedString(r.title.empty() ? std::string("Open") : r.title));
    w.set_accept_text(r.kind == DialogKind::kSave     ? "Save"
                      : r.kind == DialogKind::kFolder ? "Choose"
                                                      : "Open");
    w.set_filter_text(slint::SharedString(r.kind == DialogKind::kFolder ? std::string("Folders")
                                                                         : filter_text(r.filters)));
    w.set_file_name(slint::SharedString(r.file_name));
    w.on_up([this, s] { list(s, s->dir.has_parent_path() ? s->dir.parent_path() : s->dir); });
    w.on_select([s](int i) {
      if (i < 0 || size_t(i) >= s->paths.size()) return;
      std::error_code ec;
      if (!fs::is_directory(s->paths[size_t(i)], ec))
        s->win->set_file_name(slint::SharedString(s->paths[size_t(i)].filename().string()));
    });
    w.on_activate([this, s](int i) {
      if (i < 0 || size_t(i) >= s->paths.size()) return;
      std::error_code ec;
      const fs::path p = s->paths[size_t(i)];
      if (fs::is_directory(p, ec))
        list(s, p);
      else
        accept(s, p.string());
    });
    w.on_accept([this, s](slint::SharedString t) { accept(s, std::string(t)); });
    w.on_cancel([this, s] { finish(s, std::nullopt); });
    w.window().on_close_requested([this, s] {
      finish(s, std::nullopt);
      return slint::CloseRequestResponse::HideWindow;
    });
    list(s, s->dir);
    open_.push_back(std::move(st));
    if (setup()) setup()(w);
    w.show();
    w.invoke_focus_name();
    if (observer()) observer()(w);
  }

 private:
  void list(InAppState* s, const fs::path& dir) {
    std::error_code ec;
    s->dir = fs::weakly_canonical(dir, ec);
    if (ec) s->dir = dir;
    struct E {
      fs::path p;
      bool is_dir;
      uintmax_t size;
    };
    std::vector<E> es;
    for (const auto& e : fs::directory_iterator(s->dir, fs::directory_options::skip_permission_denied, ec)) {
      const std::string n = e.path().filename().string();
      if (n.empty() || n[0] == '.') continue;
      std::error_code ec2;
      const bool d = e.is_directory(ec2);
      if (!d && (s->req.kind == DialogKind::kFolder || !matches_filters(e.path(), s->req.filters))) continue;
      es.push_back({e.path(), d, d ? 0 : e.file_size(ec2)});
    }
    std::sort(es.begin(), es.end(), [](const E& a, const E& b) {
      if (a.is_dir != b.is_dir) return a.is_dir;
      return lower(a.p.filename().string()) < lower(b.p.filename().string());
    });
    auto model = std::make_shared<slint::VectorModel<PathEntry>>();
    s->paths.clear();
    for (const auto& e : es) {
      PathEntry pe{};
      pe.name = slint::SharedString(e.p.filename().string());
      pe.is_dir = e.is_dir;
      pe.detail = slint::SharedString(e.is_dir ? std::string() : size_text(e.size));
      model->push_back(pe);
      s->paths.push_back(e.p);
    }
    s->win->set_entries(model);
    s->win->set_current(-1);
    s->win->set_directory(slint::SharedString(s->dir.string()));
    s->win->set_error_text("");
    s->confirm_overwrite.clear();
  }

  void accept(InAppState* s, const std::string& text) {
    std::error_code ec;
    fs::path p = text.empty() ? s->dir : fs::path(text);
    if (p.is_relative()) p = s->dir / p;
    if (s->req.kind == DialogKind::kFolder) {
      if (fs::is_directory(p, ec)) return finish(s, p);
      return s->win->set_error_text(slint::SharedString("Not a folder: " + p.string()));
    }
    if (fs::is_directory(p, ec)) {
      s->win->set_file_name("");
      return list(s, p);
    }
    if (s->req.kind == DialogKind::kOpen) {
      if (fs::is_regular_file(p, ec)) return finish(s, p);
      return s->win->set_error_text(slint::SharedString("Not found: " + p.string()));
    }
    p = with_default_extension(p, s->req.filters);
    if (!fs::is_directory(p.parent_path(), ec))
      return s->win->set_error_text(slint::SharedString("No such folder: " + p.parent_path().string()));
    if (fs::exists(p, ec) && s->confirm_overwrite != p.string()) {
      s->confirm_overwrite = p.string();
      return s->win->set_error_text(slint::SharedString(p.filename().string() +
                                                        " exists. Press Save again to replace it."));
    }
    finish(s, p);
  }

  void finish(InAppState* s, std::optional<fs::path> result) {
    if (s->finished) return;
    s->finished = true;
    s->win->hide();
    DialogDone done = std::move(s->done);
    // Destroy the component later: we may be inside one of its callbacks.
    slint::Timer::single_shot(std::chrono::milliseconds(0), [this, s] {
      std::erase_if(open_, [s](const std::unique_ptr<InAppState>& p) { return p.get() == s; });
    });
    if (done) done(std::move(result));
  }

  std::vector<std::unique_ptr<InAppState>> open_;
};

}  // namespace

fs::path with_default_extension(fs::path p, const std::vector<FileFilter>& filters) {
  if (!p.has_extension() && !filters.empty() && !filters[0].extensions.empty())
    p += "." + filters[0].extensions[0];
  return p;
}

bool matches_filters(const fs::path& p, const std::vector<FileFilter>& filters) {
  if (filters.empty()) return true;
  std::string ext = lower(p.extension().string());
  if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
  for (const auto& f : filters)
    for (const auto& e : f.extensions)
      if (lower(e) == ext || e == "*") return true;
  return false;
}

void ScriptedDialogs::run(const DialogRequest& r, DialogDone done) {
  requests.push_back(r);
  std::optional<fs::path> answer;
  if (!answers.empty()) {
    answer = answers.front();
    answers.pop_front();
  }
  // Asynchronous like the real dialogs.
  slint::Timer::single_shot(std::chrono::milliseconds(0),
                            [done = std::move(done), answer] { done(answer); });
}

void set_inapp_dialog_observer(std::function<void(PathDialog&)> f) { observer() = std::move(f); }

void set_inapp_dialog_setup(std::function<void(PathDialog&)> f) { setup() = std::move(f); }

std::unique_ptr<FileDialogs> make_inapp_dialogs() { return std::make_unique<InAppDialogs>(); }

std::unique_ptr<FileDialogs> make_file_dialogs(std::string_view preference) {
  std::string pref(preference);
  if (pref.empty() || pref == "auto")
    if (const char* env = std::getenv("ISOLVER_FILE_DIALOG"); env && *env) pref = env;
  if (pref == "inapp") return make_inapp_dialogs();
  if (pref == "native" || pref == "auto" || pref.empty()) {
    if (auto d = make_native_dialogs()) return d;
    return make_inapp_dialogs();
  }
  if (auto d = make_native_dialogs(pref)) return d;  // "zenity" / "kdialog"
  return make_inapp_dialogs();
}

}  // namespace isolver
