#include "app.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>

#include "adapters.hpp"
#include "app/paths.hpp"
#include "document.hpp"
#include "menus.hpp"
#include "platform.hpp"
#include "png.hpp"
#include "shell_catalog.hpp"

namespace isolver {

namespace fs = std::filesystem;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

using TableRows = std::shared_ptr<slint::Model<std::shared_ptr<slint::Model<slint::StandardListViewItem>>>>;

// A catalog command as an entry of the app windows' menu bar (title and shortcut from the merged catalog).
MenuEntry catalog_entry(std::string_view id, bool enabled = true) {
  const auto c = find_shell_command(id);
  MenuEntry e = make_entry(std::string(id), c ? c->menu_title() : std::string(id), enabled && c);
  if (c && !c->bare_key && !c->shortcut.empty())
    if (const auto k = slint::Keys::from_parts(gs::app::shortcut_parts(c->shortcut))) e.shortcut = *k;
  return e;
}

TableRows cheat_table(const std::string& filter, int column, bool ascending) {
  auto rows = std::make_shared<slint::VectorModel<std::shared_ptr<slint::Model<slint::StandardListViewItem>>>>();
  for (const auto& r : cheat_rows(filter, column, ascending)) {
    auto row = std::make_shared<slint::VectorModel<slint::StandardListViewItem>>();
    for (const auto* t : {&r.menu, &r.title, &r.keys, &r.pio}) row->push_back(slint::StandardListViewItem{ss(*t)});
    rows->push_back(row);
  }
  return rows;
}

// Help ▸ What the Numbers Mean (gui.md §2.13 "Numbers"; our wording).
const std::pair<const char*, const char*> kNumbers[] = {
    {"Strategy frequency", "The share of a hand class's combos (weighted by how often they reach the node) that take "
                           "each action. The bands of a grid cell are these shares, most aggressive first."},
    {"Combos", "Range weight reaching the node, counted in combos (a pocket pair has 6, a suited hand 4, an "
               "offsuit hand 12), after card removal by the board."},
    {"EV", "Expected value of a hand from this node to the end of the hand, in chips (or % of the pot / big "
           "blinds: View ▸ Units), measured from the start of the street's pot as Pio does."},
    {"Equity", "The share of the pot a hand wins against the opponent's range if all remaining cards are dealt "
               "with no more betting."},
    {"EQR", "Equity realisation: EV divided by (equity x pot). Above 100% a hand realises more than its raw "
            "equity (v0.2)."},
    {"Exploitability", "How much a best-responding opponent would gain against the current strategies, averaged "
                       "over both players, in % of the starting pot. The solve stops at the target (Settings ▸ "
                       "Solver ▸ Accuracy)."},
    {"Iteration", "One Discounted CFR pass over the whole tree for both players."},
    {"Node id", "The path of actions from the root: Pio's form r:0:c:b18 (check, bet 18) or ours X/B18. Both are "
                "accepted in the node field."},
    {"Units", "Chips as entered in the spot; % pot relative to the pot at the node; big blinds from the spot's "
              "game.bb."},
};

}  // namespace

bool snapshot_window(const slint::Window& w, const std::string& png, std::string* error) {
  const auto buf = w.take_snapshot();
  if (!buf) {
    if (error) *error = "take_snapshot failed";
    return false;
  }
  return write_png_rgba(png, reinterpret_cast<const uint8_t*>(buf->begin()), buf->width(), buf->height(), error);
}

App::App(LaunchOptions o, fs::path executable)
    : opt_(std::move(o)),
      exe_(std::move(executable)),
      config_dir_(opt_.config_dir.empty() ? gs::app::settings_dir() : opt_.config_dir),
      recents_(config_dir_ / "recent.json"),
      states_(config_dir_ / "windows.json") {
  std::string err;
  settings_ = gs::app::load_settings(config_dir_ / "settings.json", &err);
  if (!err.empty()) std::fprintf(stderr, "isolver-gui: settings: %s (defaults used)\n", err.c_str());
  dialogs_ = make_file_dialogs(opt_.file_dialog);
  recents_.load();
  if (opt_.restore_state) states_.load();
  templates_ = list_templates(template_dirs(exe_, GPUSOLVER_SOURCE_DIR));
  am_file_ = std::make_shared<slint::VectorModel<MenuEntry>>();
  am_file_->push_back(catalog_entry("file.new", !templates_.empty()));
  am_file_->push_back(catalog_entry("file.open"));
  am_recent_ = std::make_shared<slint::VectorModel<MenuEntry>>();
  am_window_ = std::make_shared<slint::VectorModel<MenuEntry>>();
  am_window_->push_back(catalog_entry("window.minimize"));
  am_docs_ = std::make_shared<slint::VectorModel<MenuEntry>>();
  am_help_ = std::make_shared<slint::VectorModel<MenuEntry>>();
  am_help_->push_back(catalog_entry("help.shortcuts"));
  am_help_->push_back(catalog_entry("help.numbers"));
  // The in-app path dialog is an app window too.
  set_inapp_dialog_setup([this](PathDialog& d) {
    attach_app_menus(d, [&d] { d.invoke_cancel(); });
  });
}

App::~App() {
  set_inapp_dialog_setup(nullptr);
  install_quit_handler(nullptr);
  auto_quit_timer_.stop();
  closing_.clear();
  docs_.clear();
}

void App::start() {
  install_open_files_handler([this](std::vector<fs::path> files) {
    for (const auto& f : files) {
      event("open-files:" + f.string());
      open_path(f);
    }
  });
  install_quit_handler([this] {
    event("quit-apple-event");
    if (dry_run) return;
    request_quit();
  });
  for (const auto& f : opt_.files) open_path(f);
  if (docs_.empty()) {
    if (opt_.defer_untitled) {
      when_launched([this] {
        if (docs_.empty() && !quitting_) new_spot();
      });
    } else {
      new_spot();
    }
  }
  if (opt_.auto_quit_s > 0) {
    auto_quit_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(int64_t(opt_.auto_quit_s * 1000)),
                           [this] {
                             std::fprintf(stderr, "isolver-gui: auto-quit after %.1f s\n", opt_.auto_quit_s);
                             quit_now(exit_code_);
                           });
  }
}

int App::run() {
  slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
  return exit_code_;
}

// ---- Documents -------------------------------------------------------------------------------------------

std::vector<Document*> App::documents() const {
  std::vector<Document*> out;
  for (const auto& d : docs_) out.push_back(d.get());
  return out;
}

Document* App::frontmost() const {
  for (const auto& d : docs_)
    if (d->serial() == front_serial_) return d.get();
  return docs_.empty() ? nullptr : docs_.back().get();
}

void App::note_activated(Document& d) { front_serial_ = d.serial(); }

Document* App::open_document(DocumentSource src) {
  std::unique_ptr<Document> d;
  const fs::path path = src.path;
  try {
    d = std::make_unique<Document>(*this, next_serial_++, std::move(src));
  } catch (const std::exception& e) {
    const std::string msg = "Could not open " + path.filename().string() + ": " + e.what();
    std::fprintf(stderr, "isolver-gui: %s\n", msg.c_str());
    event("open-failed:" + msg);
    if (auto* f = frontmost()) f->set_status(msg);
    return nullptr;
  }
  Document* p = d.get();
  docs_.push_back(std::move(d));
  std::optional<WindowState> restore;
  if (opt_.restore_state) restore = states_.get(WindowStateStore::key_for(path));
  if (restore && path.empty()) {
    // Untitled windows share one record: cascade so a second one does not cover the first.
    int untitled = 0;
    for (const auto& x : docs_) untitled += x->file().empty();
    restore->x += 24.0 * (untitled - 1);
    restore->y += 24.0 * (untitled - 1);
  }
  p->show(restore);
  front_serial_ = p->serial();
  refresh_dynamic_menus();
  event("opened:" + p->display_name());
  return p;
}

Document* App::open_path(const fs::path& p) {
  std::error_code ec;
  const fs::path abs = fs::absolute(p, ec);
  for (const auto& d : docs_)
    if (!d->file().empty() && fs::equivalent(d->file(), abs, ec)) {
      d->window()->show();  // bring it forward
      front_serial_ = d->serial();
      return d.get();
    }
  DocumentSource src;
  src.path = abs;
  switch (file_kind(abs)) {
    case FileKind::kSpot: src.kind = DocumentSource::Kind::kSpotFile; break;
    case FileKind::kSolution: src.kind = DocumentSource::Kind::kSolutionFile; break;
    case FileKind::kUnknown: {
      const std::string msg = "Cannot open " + abs.filename().string() + ": not an .ispot or .isol file";
      std::fprintf(stderr, "isolver-gui: %s\n", msg.c_str());
      event("open-failed:" + msg);
      if (auto* f = frontmost()) f->set_status(msg);
      return nullptr;
    }
  }
  if (!fs::exists(abs, ec)) {
    const std::string msg = "Cannot open " + abs.string() + ": no such file";
    std::fprintf(stderr, "isolver-gui: %s\n", msg.c_str());
    event("open-failed:" + msg);
    if (auto* f = frontmost()) f->set_status(msg);
    return nullptr;
  }
  Document* d = open_document(std::move(src));
  if (d) {
    recents_.add(abs);
    recents_.save();
    refresh_dynamic_menus();
  }
  return d;
}

Document* App::new_spot() {
  DocumentSource src;
  src.kind = DocumentSource::Kind::kNewSpot;
  if (!templates_.empty()) {
    try {
      src.spot = SpotDocument::load(templates_[0].file);
      src.spot.set_name("");
      src.spot.doc.erase("solutions");
    } catch (const std::exception& e) {
      std::fprintf(stderr, "isolver-gui: template %s: %s\n", templates_[0].file.string().c_str(), e.what());
    }
  }
  if (src.spot.doc.empty() || !src.spot.doc.contains("spot")) {
    std::fprintf(stderr, "isolver-gui: no spot template found (schemas/examples); New Spot is unavailable\n");
    return nullptr;
  }
  return open_document(std::move(src));
}

Document* App::new_from_template(size_t index) {
  if (index >= templates_.size()) return nullptr;
  DocumentSource src;
  src.kind = DocumentSource::Kind::kNewSpot;
  try {
    src.spot = SpotDocument::load(templates_[index].file);
    src.spot.doc.erase("solutions");
  } catch (const std::exception& e) {
    if (auto* f = frontmost()) f->set_status(std::string("Template: ") + e.what());
    return nullptr;
  }
  return open_document(std::move(src));
}

void App::open_with_dialog(Document* parent) {
  DialogRequest r;
  r.kind = DialogKind::kOpen;
  r.title = "Open";
  r.directory = library_folder(int(gs::app::LibraryFolder::kTrees));
  r.filters = {{"iSolver documents", {"ispot", "isol", "json"}}};
  r.parent = parent ? &parent->window()->window() : nullptr;
  dialogs_->run(r, [this](std::optional<fs::path> p) {
    if (p) open_path(*p);
  });
}

void App::document_closed(Document& d) {
  auto it = std::find_if(docs_.begin(), docs_.end(), [&](const auto& x) { return x.get() == &d; });
  if (it == docs_.end()) return;
  closing_.push_back(std::move(*it));
  docs_.erase(it);
  // Destroy after the current callback returns (we are inside one of the document's own handlers).
  slint::Timer::single_shot(std::chrono::milliseconds(0), [this] { closing_.clear(); });
  event("document-closed");
  refresh_dynamic_menus();
  // The app quits with its last document window (also on macOS, a deviation from the Mac convention:
  // without a window there is no menu bar to reopen one from; gui_s1_shell.md).
  if (docs_.empty() && !quitting_) quit_now(exit_code_);
}

// ---- Commands --------------------------------------------------------------------------------------------

bool App::is_app_command(std::string_view id) {
  return id.starts_with("app.") || id == "file.new" || id == "file.open" || id.starts_with("file.recent") ||
         id.starts_with("file.template:") || id == "help.shortcuts" || id == "help.numbers" ||
         id.starts_with("window.doc:");
}

void App::app_command(std::string_view id, Document* from) {
  if (from) note_activated(*from);
  if (id == "app.quit") {
    request_quit();
  } else if (id == "app.settings") {
    show_settings();
  } else if (id == "app.about") {
    show_about();
  } else if (id == "file.new") {
    new_spot();
  } else if (id == "file.open") {
    open_with_dialog(from);
  } else if (id == "file.recent.clear") {
    recents_.clear();
    recents_.save();
    refresh_dynamic_menus();
  } else if (id.starts_with("file.recent:")) {
    const auto list = recents_.list();
    const size_t i = size_t(std::atoi(std::string(id.substr(12)).c_str()));
    if (i < list.size()) open_path(list[i]);
  } else if (id.starts_with("file.template:")) {
    new_from_template(size_t(std::atoi(std::string(id.substr(14)).c_str())));
  } else if (id == "help.shortcuts") {
    show_shortcuts();
  } else if (id == "help.numbers") {
    show_numbers();
  } else if (id.starts_with("window.doc:")) {
    const int serial = std::atoi(std::string(id.substr(11)).c_str());
    for (const auto& d : docs_)
      if (d->serial() == serial) {
        d->window()->show();
        front_serial_ = serial;
      }
  }
}

void App::refresh_dynamic_menus() {
  std::vector<DynamicItem> templates, recent, windows;
  for (size_t i = 0; i < templates_.size(); ++i) templates.push_back({"file.template:" + std::to_string(i), templates_[i].title});
  const auto list = recents_.list();
  for (size_t i = 0; i < list.size(); ++i)
    recent.push_back({"file.recent:" + std::to_string(i),
                      list[i].filename().string() + "  —  " + list[i].parent_path().filename().string()});
  for (const auto& d : docs_) {
    DynamicItem w{"window.doc:" + std::to_string(d->serial()), d->display_name()};
    w.checkable = true;
    windows.push_back(std::move(w));
  }
  for (const auto& d : docs_) d->set_dynamic_menus(templates, recent, windows);
  // The app windows' menu bar: Open Recent (+ Clear Menu) and the document list.
  std::vector<MenuEntry> rows;
  for (const auto& r : recent) rows.push_back(make_entry(r.id, r.title, true));
  rows.push_back(catalog_entry("file.recent.clear", !recent.empty()));
  am_recent_->set_vector(rows);
  rows.clear();
  for (const auto& w : windows) rows.push_back(make_entry(w.id, w.title, true));
  am_docs_->set_vector(rows);
}

template <class W>
void App::attach_app_menus(W& w, std::function<void()> close) {
  const auto& g = w.template global<AppMenu>();
  g.set_file(am_file_);
  g.set_recent(am_recent_);
  g.set_window(am_window_);
  g.set_documents(am_docs_);
  g.set_help(am_help_);
  slint::Window* win = &w.window();
  g.on_command([this, win, close = std::move(close)](slint::SharedString id) {
    app_window_command(std::string_view(id), *win, close);
  });
}

void App::app_window_command(std::string_view id, slint::Window& w, const std::function<void()>& close) {
  event("app-window-command:" + std::string(id));
  if (dry_run) return;
  if (id == "file.close") {
    if (close) close();
  } else if (id == "window.minimize") {
    w.set_minimized(true);
  } else {
    app_command(id, nullptr);
  }
}

void App::note_saved(const fs::path& p) {
  recents_.add(p);
  recents_.save();
  refresh_dynamic_menus();
}

fs::path App::library_folder(int which) const {
  const fs::path root =
      settings_.files.library_root.empty() ? gs::app::default_library_root() : fs::path(settings_.files.library_root);
  return gs::app::library_folder(root, gs::app::LibraryFolder(which));
}

void App::report(const std::string& line) {
  std::printf("%s\n", line.c_str());
  std::fflush(stdout);
  if (!opt_.report.empty()) std::ofstream(opt_.report, std::ios::app) << line << "\n";
}

// ---- Confirmation ----------------------------------------------------------------------------------------

void App::confirm(const ConfirmSpec& spec, std::function<void(Answer)> done) {
  if (confirm_done_) {  // one question at a time
    confirm_queue_.emplace_back(spec, std::move(done));
    return;
  }
  if (!confirm_) {
    confirm_ = ConfirmDialog::create();
    attach_app_menus(**confirm_, [this] { answer_confirm(Answer::kCancel); });
    (*confirm_)->on_answered([this](int a) { answer_confirm(Answer(a)); });
    (*confirm_)->window().on_close_requested([this] {
      answer_confirm(Answer::kCancel);
      return slint::CloseRequestResponse::HideWindow;
    });
  }
  auto& c = **confirm_;
  c.set_dialog_title(ss(spec.title));
  c.set_message(ss(spec.message));
  c.set_detail(ss(spec.detail));
  c.set_accept_text(ss(spec.accept));
  c.set_destructive_text(ss(spec.destructive));
  c.set_cancel_text(ss(spec.cancel));
  confirm_done_ = std::move(done);
  event("confirm:" + spec.message);
  c.show();
}

void App::answer_confirm(Answer a) {
  if (!confirm_done_) return;
  auto done = std::move(confirm_done_);
  confirm_done_ = nullptr;
  if (confirm_) (*confirm_)->hide();
  event("answer:" + std::to_string(int(a)));
  done(a);
  if (!confirm_done_ && !confirm_queue_.empty()) {
    auto next = std::move(confirm_queue_.front());
    confirm_queue_.erase(confirm_queue_.begin());
    confirm(next.first, std::move(next.second));
  }
}

// ---- Quit ------------------------------------------------------------------------------------------------

void App::request_quit() {
  if (confirm_done_ && confirm_) {  // a question is open: answer it first
    (*confirm_)->show();
    event("quit-deferred");
    return;
  }
  if (quitting_) return;
  quitting_ = true;
  std::vector<int> serials;
  for (const auto& d : docs_) serials.push_back(d->serial());
  quit_next(std::move(serials));
}

void App::quit_next(std::vector<int> serials) {
  while (!serials.empty()) {
    const int s = serials.front();
    serials.erase(serials.begin());
    Document* d = nullptr;
    for (const auto& x : docs_)
      if (x->serial() == s) d = x.get();
    if (!d) continue;
    d->window()->show();
    d->request_close([this, rest = serials](bool closed) {
      if (!closed) {
        quitting_ = false;  // the user cancelled: stop quitting
        event("quit-cancelled");
        return;
      }
      quit_next(rest);
    });
    return;
  }
  quit_now(exit_code_);
}

void App::quit_now(int exit_code) {
  exit_code_ = exit_code;
  quitting_ = true;
  for (const auto& d : documents()) d->close_now();
  hide_app_windows();
  if (confirm_) (*confirm_)->hide();
  slint::quit_event_loop();
}

void App::hide_app_windows() {
  if (settings_win_) (*settings_win_)->hide();
  if (about_) (*about_)->hide();
  if (shortcuts_) (*shortcuts_)->hide();
  if (numbers_) (*numbers_)->hide();
}

// ---- App windows -----------------------------------------------------------------------------------------

void App::show_about() {
  if (!about_) {
    about_ = AboutWindow::create();
    auto& a = **about_;
    attach_app_menus(a, [this] { (*about_)->hide(); });
    a.set_version(ISOLVER_VERSION);
    a.set_engines(ss("Engine: hu_postflop (heads-up NLHE postflop; backends hybrid and cpu)"));
    std::string build = std::string("UI: Slint ") + SLINT_VERSION_STRING + " (royalty-free licence)";
#if defined(__clang__)
    build += ", clang " + std::to_string(__clang_major__) + "." + std::to_string(__clang_minor__);
#endif
#ifdef NDEBUG
    build += ", release build";
#else
    build += ", debug build";
#endif
    a.set_build_info(ss(build));
    a.set_credits(
        "Discounted CFR (Brown & Sandholm). Interaction model after PioSOLVER; all text and code are our own. "
        "Slint is used under its Royalty-free Desktop, Mobile and Web Applications licence, which asks for the "
        "attribution above.");
    a.on_ok_clicked([this] { (*about_)->hide(); });
  }
  (*about_)->show();
  event("about-shown");
}

void App::show_shortcuts() {
  if (!shortcuts_) {
    shortcuts_ = ShortcutsWindow::create();
    auto& s = **shortcuts_;
    attach_app_menus(s, [this] { (*shortcuts_)->hide(); });
    s.set_rows(cheat_table("", -1, true));
    s.on_filter_edited([this](slint::SharedString f) {
      (*shortcuts_)->set_rows(cheat_table(std::string(f), sort_column_, sort_ascending_));
    });
    s.on_sort([this](int col, bool asc) {
      sort_column_ = col;
      sort_ascending_ = asc;
      event("sort:" + std::to_string(col) + (asc ? "+" : "-"));
      (*shortcuts_)->set_rows(cheat_table(std::string((*shortcuts_)->get_filter()), col, asc));
    });
  }
  (*shortcuts_)->show();
}

void App::show_numbers() {
  if (!numbers_) {
    numbers_ = NumbersWindow::create();
    attach_app_menus(**numbers_, [this] { (*numbers_)->hide(); });
    auto rows = std::make_shared<slint::VectorModel<InfoRow>>();
    for (const auto& [k, v] : kNumbers) rows->push_back(InfoRow{k, v});
    (*numbers_)->set_rows(rows);
  }
  (*numbers_)->show();
}

void App::show_settings(int tab) {
  if (!settings_win_) {
    settings_win_ = SettingsWindow::create();
    auto& w = **settings_win_;
    attach_app_menus(w, [this] { (*settings_win_)->hide(); });
    w.set_max_threads(int(std::max(1u, std::thread::hardware_concurrency())));
#ifdef __APPLE__
    w.set_primary_name("⌘");
    w.set_control_name("⌃");
#else
    w.set_primary_name("Ctrl");
    w.set_control_name("Super");
#endif
    w.on_apply([this] { apply_settings_window(); });
    w.on_choose_library([this] {
      DialogRequest r;
      r.kind = DialogKind::kFolder;
      r.title = "Choose the Library Folder";
      r.directory = settings_.files.library_root.empty() ? gs::app::default_library_root()
                                                         : fs::path(settings_.files.library_root);
      r.parent = &(*settings_win_)->window();
      dialogs_->run(r, [this](std::optional<fs::path> p) {
        if (!p) return;
        auto s = settings_;
        s.files.library_root = p->string();
        set_settings(s);
        fill_settings_window();
      });
    });
    w.on_reveal_library([this] {
      const fs::path root = settings_.files.library_root.empty() ? gs::app::default_library_root()
                                                                 : fs::path(settings_.files.library_root);
      std::error_code ec;
      fs::create_directories(root, ec);
      reveal_in_file_manager(root);
    });
    w.on_default_library([this] {
      auto s = settings_;
      s.files.library_root.clear();
      set_settings(s);
      fill_settings_window();
    });
  }
  fill_settings_window();
  if (tab >= 0) (*settings_win_)->set_select_tab(tab);
  (*settings_win_)->show();
  event("settings-shown");
}

void App::fill_settings_window() {
  if (!settings_win_) return;
  filling_settings_ = true;
  auto& w = **settings_win_;
  const auto& s = settings_;
  w.set_palette_index(int(s.appearance.palette));
  w.set_shading_index(int(s.appearance.shading));
  w.set_band_order_index(int(s.appearance.band_order));
  w.set_fill_index(s.appearance.fill_by_weight ? 0 : 1);
  auto sw = std::make_shared<slint::VectorModel<slint::Color>>();
  auto names = std::make_shared<slint::VectorModel<slint::SharedString>>();
  const auto pal = s.action_palette();
  for (int k = 0; k < gs::app::kNumPaletteKeys; ++k) {
    sw->push_back(to_slint(pal.color(gs::app::PaletteKey(k))));
    names->push_back(ss(std::string(gs::app::key_name(gs::app::PaletteKey(k)))));
  }
  w.set_swatches(sw);
  w.set_swatch_names(names);
  w.set_units_index(int(s.data.units));
  w.set_node_id_index(int(s.data.node_id));
  w.set_refresh_index(s.data.refresh_on_hover ? 0 : 1);
  w.set_folded_hands(s.data.show_folded_hands);
  w.set_backend_index(s.solver.backend == "cpu" ? 1 : 0);
  w.set_perf_index(s.solver.perf == gs::api::Performance::kBackground ? 1
                   : s.solver.perf == gs::api::Performance::kMax      ? 2
                                                                      : 0);
  w.set_threads(s.solver.threads);
  w.set_accuracy_text(ss(gs::app::NumberFormat::fixed(s.solver.accuracy_pct, 2)));
  w.set_max_iterations_text(ss(std::to_string(s.solver.max_iterations)));
  w.set_isomorphism(s.solver.isomorphism);
  w.set_memory_warning(int(s.solver.memory_warning * 100 + 0.5));
  w.set_solver_error("");
  w.set_library_root(ss(s.files.library_root.empty() ? gs::app::default_library_root().string() + " (default)"
                                                     : s.files.library_root));
  w.set_vertical_index(s.shortcuts.vertical_browsing_ctrl ? 1 : 0);
  w.set_number_keys(s.shortcuts.number_keys_take_actions);
  filling_settings_ = false;
}

void App::apply_settings_window() {
  if (!settings_win_ || filling_settings_) return;
  auto& w = **settings_win_;
  auto s = settings_;
  s.appearance.palette = gs::app::PalettePreset(std::clamp(w.get_palette_index(), 0, 1));
  s.appearance.shading = gs::app::SizeShading(std::clamp(w.get_shading_index(), 0, 1));
  s.appearance.band_order = gs::app::BandOrder(std::clamp(w.get_band_order_index(), 0, 1));
  s.appearance.fill_by_weight = w.get_fill_index() == 0;
  s.data.units = gs::app::Units(std::clamp(w.get_units_index(), 0, 2));
  s.data.node_id = gs::app::NodeIdForm(std::clamp(w.get_node_id_index(), 0, 1));
  s.data.refresh_on_hover = w.get_refresh_index() == 0;
  s.data.show_folded_hands = w.get_folded_hands();
  s.solver.backend = w.get_backend_index() == 1 ? "cpu" : "hybrid";
  s.solver.perf = w.get_perf_index() == 1   ? gs::api::Performance::kBackground
                  : w.get_perf_index() == 2 ? gs::api::Performance::kMax
                                            : gs::api::Performance::kBalanced;
  s.solver.threads = std::max(0, w.get_threads());
  std::string error;
  const std::string acc(w.get_accuracy_text());
  char* end = nullptr;
  const double a = std::strtod(acc.c_str(), &end);
  if (!acc.empty() && end && !*end && a > 0 && a < 100)
    s.solver.accuracy_pct = a;
  else
    error = "Accuracy: a percentage between 0 and 100";
  const std::string mi(w.get_max_iterations_text());
  const long long m = std::strtoll(mi.c_str(), &end, 10);
  if (!mi.empty() && end && !*end && m >= 0)
    s.solver.max_iterations = uint32_t(m);
  else
    error = "Max iterations: a whole number";
  s.solver.isomorphism = w.get_isomorphism();
  s.solver.memory_warning = std::clamp(w.get_memory_warning(), 10, 100) / 100.0;
  s.shortcuts.vertical_browsing_ctrl = w.get_vertical_index() == 1;
  s.shortcuts.number_keys_take_actions = w.get_number_keys();
  w.set_solver_error(ss(error));
  if (!(s == settings_)) set_settings(s);
  // Swatches follow the palette preset.
  auto sw = std::make_shared<slint::VectorModel<slint::Color>>();
  const auto pal = settings_.action_palette();
  for (int k = 0; k < gs::app::kNumPaletteKeys; ++k) sw->push_back(to_slint(pal.color(gs::app::PaletteKey(k))));
  w.set_swatches(sw);
}

void App::set_settings(const gs::app::Settings& s) {
  settings_ = s;
  std::string err;
  if (!gs::app::save_settings(settings_, config_dir_ / "settings.json", &err))
    std::fprintf(stderr, "isolver-gui: saving settings: %s\n", err.c_str());
  event("settings-changed");
  for (const auto& d : docs_) d->apply_settings(settings_);
}

}  // namespace isolver
