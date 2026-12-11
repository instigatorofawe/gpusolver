#include "app/app_model.hpp"

#include <algorithm>
#include <system_error>

#include "app/paths.hpp"

namespace gs::app {

namespace fs = std::filesystem;
using gs::api::Code;
using gs::api::Status;

namespace {
fs::path normal(const fs::path& p) {
  if (p.empty()) return p;
  std::error_code ec;
  fs::path a = fs::absolute(p, ec);
  return (ec ? p : a).lexically_normal();
}
bool is_solution_file(const fs::path& p) { return recent_kind_of(p) == RecentKind::kSolution; }
}  // namespace

AppPaths AppPaths::defaults() {
  AppPaths p = under(settings_dir());
  return p;
}

AppPaths AppPaths::under(const fs::path& dir) {
  AppPaths p;
  p.settings_file = dir / "settings.json";
  p.recent_file = dir / "recent.json";
  p.state_file = dir / "state.json";
  p.recovery_dir = dir / "Recovery";
  p.rake_file = dir / "rake_structures.json";  // UA5
  p.abstraction_file = dir / "abstractions.json";  // UA7
  return p;
}

AppModel::AppModel(AppPaths paths, UiPoster post_to_ui, std::string engine_id)
    : paths_(std::move(paths)),
      post_(std::move(post_to_ui)),
      engine_id_(std::move(engine_id)),
      settings_(paths_.settings_file),
      recent_(paths_.recent_file),
      ui_state_(paths_.state_file),
      registry_(paths_.recovery_dir / "Parked") {
  settings_token_ = settings_.subscribe([this](const Settings& before, const Settings& now) {
    if (before.library_root_path() != now.library_root_path()) switch_library(now.library_root_path());
    for (auto& w : windows_)
      if (w->apply_settings(now) && on_settings_applied) on_settings_applied(*w);
  });
}

AppModel::~AppModel() {
  exact_alive_.reset();  // UA2: answers of the exact-solve helper thread still queued are dropped
  settings_.unsubscribe(settings_token_);
  for (const auto& w : windows_) registry_.remove(w.get());
  windows_.clear();
  registry_.clear_cache();
}

void AppModel::load() {
  load_errors_.clear();
  std::string err;
  if (!settings_.load(&err)) load_errors_.push_back("Settings: " + err);
  if (settings_.load_info().newer)
    load_errors_.push_back("Settings: written by a newer iSolver; unknown settings are kept but not used");
  err.clear();
  if (!recent_.load(&err)) load_errors_.push_back("Recent files: " + err);
  err.clear();
  if (!ui_state_.load(&err)) load_errors_.push_back("Window state: " + err);
  err.clear();
  rake_library_ = RakeLibrary(paths_.rake_file);  // UA5
  if (!rake_library_.load(&err) || !err.empty()) load_errors_.push_back("Rake structures: " + err);
  err.clear();
  abstraction_library_ = AbstractionLibrary(paths_.abstraction_file);  // UA7
  if (!abstraction_library_.load(&err) || !err.empty()) load_errors_.push_back("Card abstractions: " + err);
  err.clear();
  const fs::path root = library_root();
  if (!ensure_library(root, &err)) load_errors_.push_back("Library: " + err);
  favorites_ = Favorites(root / "favorites.json");
  err.clear();
  if (!favorites_.load(&err)) load_errors_.push_back("Favorites: " + err);
  favorites_loaded_ = true;
}

void AppModel::switch_library(const fs::path& root) {
  std::string err;
  if (!favorites_loaded_) return;  // before load(): load() sets the library up
  if (!favorites_.file().empty() && !favorites_.save(&err)) error_ = "Favorites: " + err;
  err.clear();
  if (!ensure_library(root, &err)) error_ = "Library: " + err;
  favorites_ = Favorites(root / "favorites.json");
  err.clear();
  if (!favorites_.load(&err)) error_ = "Favorites: " + err;
  if (on_favorites_changed) on_favorites_changed();
}

WorkspaceEnv AppModel::env() {
  WorkspaceEnv e;
  e.engine_id = engine_id_;
  e.post_to_ui = post_;
  e.library_root = library_root();
  e.recovery_dir = paths_.recovery_dir;
  e.on_file_used = [this](const fs::path& p) { used(p); };
  if (customize_env) customize_env(e);
  return e;
}

void AppModel::used(const fs::path& p) {
  recent_.add(p);
  recent_.save();
  if (on_recent_changed) on_recent_changed();
  if (is_solution_file(p) && on_solution_file_used) on_solution_file_used(p);
}

Workspace* AppModel::new_window(SpotDocument doc, fs::path file) {
  if (doc.spot_json.empty()) doc = default_spot_document(paths_.templates_dir);
  windows_.push_back(std::make_unique<Workspace>(env(), settings_.current(), std::move(doc), std::move(file)));
  Workspace* w = windows_.back().get();
  registry_.add(w);
  return w;
}

Workspace* AppModel::new_from_template(const fs::path& template_file, Status* error) {
  auto d = load_spot_document(template_file, error);
  if (!d) return nullptr;
  d->solutions.clear();
  d->last_path.clear();
  d->view.clear();
  return new_window(std::move(*d));
}

Workspace* AppModel::find(const fs::path& file) const {
  const fs::path key = normal(file);
  for (const auto& w : windows_) {
    if (!w->document().untitled() && normal(w->document().file()) == key) return w.get();
    if (w->browse_mode() && normal(w->solution_file()) == key) return w.get();
  }
  return nullptr;
}

void AppModel::restore_ui_state(Workspace& w, const fs::path& key) {
  const auto s = ui_state_.document(key);
  if (!s) return;
  if (!s->panels.empty()) w.set_panels_for(ActiveBrowserLayout::kLarge, Workspace::decode_panels(s->panels));
  if (!s->small_panels.empty())
    w.set_panels_for(ActiveBrowserLayout::kSmall, Workspace::decode_panels(s->small_panels));
  w.set_small_main_tab(s->small_tab);
  w.set_dock_tab_for(ActiveBrowserLayout::kLarge, s->large_dock_tab);
  w.set_dock_tab_for(ActiveBrowserLayout::kSmall, s->small_dock_tab);
  if (!s->view.empty()) {
    ViewState v = ViewState::decode(s->view);
    w.browser().set_view(v);
  }
  const SpotDocument& d = w.document().doc();
  w.document().set_ui_state(s->last_path.empty() ? d.last_path : s->last_path, s->view.empty() ? d.view : s->view);
}

Workspace* AppModel::open(const fs::path& file, Status* error) {
  if (Workspace* w = find(file)) {
    used(normal(file));
    return w;
  }
  if (is_solution_file(file)) {
    // The header first (milliseconds, MC7b): the window's kind (preflop or heads-up tabs, its seat count)
    // is fixed when the UI creates it, which happens before a helper thread's probe could answer.
    gs::api::SolutionProbe probe = gs::api::probe_solution(file.string());
    windows_.push_back(std::make_unique<Workspace>(env(), settings_.current(), SpotDocument{}, fs::path{}));
    Workspace* w = windows_.back().get();
    restore_ui_state(*w, normal(file));  // the last node / view of this .isol (used when it opens)
    Status st = w->open_solution(file, std::move(probe));
    if (!st.ok()) {
      if (error) *error = st;
      windows_.pop_back();
      return nullptr;
    }
    registry_.add(w);
    return w;
  }
  Status st;
  auto d = load_spot_document(file, &st);
  if (!d) {
    if (error) *error = st;
    recent_.remove(file);
    return nullptr;
  }
  Workspace* w = new_window(std::move(*d), normal(file));
  // The last node and view of this file (written at every close and quit) win over the document's own ui
  // block, which only changes when the document is saved.
  restore_ui_state(*w, normal(file));
  used(normal(file));
  return w;
}

Workspace* AppModel::open_at(const fs::path& file, const std::string& path, const std::optional<ViewState>& view,
                             Status* error) {
  const std::string target = path.empty() ? "-" : path;
  Workspace* w = open(file, error);
  if (!w) return nullptr;
  if (view) {
    ViewState v = *view;
    v.tab = Tab::kBrowser;
    w->browser().set_view(v);
    w->document().set_ui_state(target, v.encode());
  } else {
    w->set_tab(Tab::kBrowser);
    w->document().set_ui_state(target, w->browser().view().encode());
  }
  if (w->browser().source()) w->browser().go_to(target);
  return w;
}

Workspace* AppModel::continue_solution_file(const fs::path& file, Status* error, std::string known_spot_json,
                                            Outcome* outcome) {
  Workspace* w = new_window(SpotDocument{});
  const Outcome o = w->continue_from_file(file, std::move(known_spot_json));
  if (!o.status.ok()) {
    if (error) *error = o.status;
    close_window(w);
    return nullptr;
  }
  if (outcome) *outcome = o;
  return w;
}

void AppModel::close_window(Workspace* w) {
  const auto it = std::find_if(windows_.begin(), windows_.end(), [&](const auto& p) { return p.get() == w; });
  if (it == windows_.end()) return;
  registry_.remove(w);
  // UA2: the session table keeps a closed exact solve by its file; links to a closed blueprint window go.
  if (const std::string id = w->solution_id(); !id.empty() && w->browse_mode() && !w->solution_file().empty())
    closed_files_.emplace_back(id, w->solution_file());
  for (auto& e : exact_session_)
    if (e.window == w) {
      e = synced(e);
      e.window = nullptr;
    }
  for (const auto& o : windows_) o->forget_blueprint(w);
  availability_.erase(std::remove_if(availability_.begin(), availability_.end(),
                                     [&](const auto& p) { return p.first == w; }),
                      availability_.end());
  w->remember_ui_state();
  const fs::path key = w->browse_mode() ? w->solution_file() : w->document().file();
  if (!key.empty())
    ui_state_.set_document(normal(key),
                           {w->document().doc().last_path, w->document().doc().view, 0,
                            Workspace::encode_panels(w->panels_for(ActiveBrowserLayout::kLarge)),
                            Workspace::encode_panels(w->panels_for(ActiveBrowserLayout::kSmall)),
                            w->small_main_tab(), w->dock_tab_for(ActiveBrowserLayout::kLarge),
                            w->dock_tab_for(ActiveBrowserLayout::kSmall)});
  windows_.erase(it);
}

std::vector<Workspace*> AppModel::windows() const {
  std::vector<Workspace*> out;
  for (const auto& w : windows_) out.push_back(w.get());
  return out;
}

Workspace* AppModel::edit_as_new(const Workspace& from) { return new_window(from.spot_as_new()); }

std::vector<Workspace*> AppModel::quit_review() const {
  std::vector<Workspace*> out;
  for (const auto& w : windows_)
    if (w->close_prompt()) out.push_back(w.get());
  return out;
}

bool AppModel::save_state() {
  std::vector<fs::path> open;
  for (const auto& w : windows_) {
    w->remember_ui_state();
    const fs::path key = w->browse_mode() ? w->solution_file() : w->document().file();
    if (key.empty()) continue;
    ui_state_.set_document(normal(key),
                           {w->document().doc().last_path, w->document().doc().view, 0,
                            Workspace::encode_panels(w->panels_for(ActiveBrowserLayout::kLarge)),
                            Workspace::encode_panels(w->panels_for(ActiveBrowserLayout::kSmall)),
                            w->small_main_tab(), w->dock_tab_for(ActiveBrowserLayout::kLarge),
                            w->dock_tab_for(ActiveBrowserLayout::kSmall)});
    open.push_back(normal(key));
  }
  ui_state_.set_open_documents(std::move(open));
  std::string err;
  bool ok = ui_state_.save(&err);
  if (!ok) error_ = err;
  if (!recent_.save(&err)) {
    ok = false;
    error_ = err;
  }
  if (!favorites_.save(&err)) {
    ok = false;
    error_ = err;
  }
  return ok;
}

std::vector<fs::path> AppModel::documents_to_reopen() const {
  if (!settings_.current().files.reopen_documents) return {};
  std::vector<fs::path> out;
  std::error_code ec;
  for (const auto& p : ui_state_.open_documents())
    if (fs::exists(p, ec)) out.push_back(p);
  return out;
}

std::vector<RecoveryEntry> AppModel::recoveries() const { return list_recoveries(paths_.recovery_dir); }

Workspace* AppModel::restore_recovery(const RecoveryEntry& e, Status* error) {
  Status st;
  auto d = load_spot_document(e.copy, &st);
  if (!d) {
    // A copy left by an older version (gs.spotdoc/1) can never be restored: the caller shows the message once
    // and the copy goes, so later launches do not offer it again. Other failures keep it (Discard removes it).
    if (st.code == Code::kFormat && st.message == kLegacySpotFileMessage) discard_recovery(e);
    if (error) *error = std::move(st);
    return nullptr;
  }
  // The recovered content opens as an edit of its original file (or untitled), so Save writes it back.
  SpotDocument original = d.value();
  fs::path file;
  std::error_code ec;
  if (!e.original.empty() && fs::exists(e.original, ec)) {
    file = e.original;
    if (auto o = load_spot_document(file)) original = *o;
  }
  Workspace* w = new_window(original, file);
  const SpotDocument recovered = *d;
  w->document().update("Recover Changes", [&](SpotDocument& x) {
    const auto keep_ui = std::make_pair(x.last_path, x.view);
    x = recovered;
    x.last_path = keep_ui.first;
    x.view = keep_ui.second;
  });
  discard_recovery(e);
  return w;
}

void AppModel::update_settings(const Settings& s) { settings_.update(s); }

bool AppModel::add_favorite(const Workspace& w) {
  const std::string id = w.solution_id();
  if (id.empty()) return false;
  Favorite f;
  f.solution_id = id;
  f.file = w.browse_mode() ? w.solution_file().string()
                           : (w.job().last_save() ? w.job().last_save()->file : std::string());
  f.path = w.browser().path();
  f.view = w.browser().view().encode();
  f.title = w.favorite_title();
  if (!favorites_.add(std::move(f))) return false;
  favorites_.save();
  if (on_favorites_changed) on_favorites_changed();
  return true;
}

bool AppModel::add_spot_favorite(const Workspace& w) {
  const std::string id = w.solution_id();
  if (id.empty()) return false;
  Favorite f;
  f.solution_id = id;
  f.file = w.browse_mode() ? w.solution_file().string()
                           : (w.job().last_save() ? w.job().last_save()->file : std::string());
  f.path = "-";
  f.view = w.browser().view().encode();
  f.title = w.browse_mode() ? w.solution_file().stem().string() : w.document().display_name();
  if (!favorites_.add(std::move(f))) return false;
  favorites_.save();
  if (on_favorites_changed) on_favorites_changed();
  return true;
}

bool AppModel::remove_favorite(size_t index) {
  if (!favorites_.remove_at(index)) return false;
  favorites_.save();
  if (on_favorites_changed) on_favorites_changed();
  return true;
}

bool AppModel::rename_favorite(size_t index, const std::string& title) {
  if (!favorites_.rename_at(index, title)) return false;
  favorites_.save();
  if (on_favorites_changed) on_favorites_changed();
  return true;
}

bool AppModel::is_favorite(const Workspace& w) const {
  const std::string id = w.solution_id();
  return !id.empty() && favorites_.contains(id, w.browser().path());
}

// UA7: tasks that ended since the last poll go into the library (ua7.md §3.4).
std::vector<AbstractionTaskSnapshot> AppModel::poll_abstractions() {
  std::vector<AbstractionTaskSnapshot> ended = abstraction_builds_.finished_since(abstraction_seen_);
  for (const AbstractionTaskSnapshot& s : ended) {
    abstraction_seen_ = std::max(abstraction_seen_, s.id);
    if (s.state != AbstractionTaskState::kDone) continue;
    if (s.kind == AbstractionTaskKind::kBuild)
      abstraction_library_.record(s.result, s.spec, s.name, s.elapsed_s);
    else
      abstraction_library_.record(s.result, std::nullopt, std::string(), 0);
  }
  if (!ended.empty()) abstraction_library_.refresh();
  return ended;
}

}  // namespace gs::app
