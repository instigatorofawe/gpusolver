#include "app.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <nlohmann/json.hpp>
#include <thread>
#include <utility>

#include "about_info.hpp"
#include "adapters.hpp"
#include "app/deep_link.hpp"
#include "app/features.hpp"
#include "app/grid_model.hpp"
#include "app/paths.hpp"
#include "app/preflop.hpp"
#include "app/solution_sheet.hpp"
#include "document.hpp"
#include "gpusolver/api/threads.hpp"
#include "library_controller.hpp"
#include "menus.hpp"
#include "platform.hpp"
#include "png.hpp"
#include "shell_catalog.hpp"
#include "shell_store.hpp"
#include "trainer_controller.hpp"
#include "tree_tab.hpp"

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
    for (const auto* t : {&r.menu, &r.title, &r.keys}) row->push_back(slint::StandardListViewItem{ss(*t)});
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
           "blinds: View ▸ Units), measured from the start of the street's pot."},
    {"Equity", "The share of the pot a hand wins against the opponent's range if all remaining cards are dealt "
               "with no more betting."},
    {"EQR", "Equity realisation: EV divided by (equity x pot). Above 100% a hand realises more than its raw "
            "equity."},
    {"Exploitability", "How much a best-responding opponent would gain against the current strategies, averaged "
                       "over both players, in % of the starting pot. The solve stops at the target (Settings ▸ "
                       "Solver ▸ Accuracy)."},
    {"Iteration", "One Discounted CFR pass over the whole tree for both players."},
    {"Node id", "The path of actions from the root, in the r:0 form r:0:c:b18 (check, bet 18) or the canonical "
                "form X/B18. Both are accepted in the node field."},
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

namespace {

gs::app::AppPaths app_paths(const LaunchOptions& o, const fs::path& exe) {
  gs::app::AppPaths p =
      o.config_dir.empty() ? gs::app::AppPaths::defaults() : gs::app::AppPaths::under(o.config_dir);
  p.templates_dir = builtin_templates_dir(exe, effective_source_dir(GPUSOLVER_SOURCE_DIR));
  return p;
}

// A fresh config dir with a library root of its own (gate, smoke): written before the AppModel loads.
void seed_library_root(const LaunchOptions& o, const fs::path& settings_file) {
  std::error_code ec;
  if (o.library_root.empty() || fs::exists(settings_file, ec)) return;
  gs::app::Settings s;
  s.files.library_root = o.library_root.string();
  std::string err;
  if (!gs::app::save_settings(s, settings_file, &err)) std::fprintf(stderr, "isolver-gui: %s\n", err.c_str());
}

// Push the Settings theme and the data colours to one window's token globals (ui/tokens/theme.slint): a
// swatch (fill + WCAG label ink) per action key of the preset with its overrides, samples of the heat scales
// the EV/Equity and Range views use with the current heat palette, and the suit colours of the deck setting.
template <class W>
void push_theme_and_data_colors(W& w, const gs::app::Settings& s) {
  using gs::app::PaletteKey;
  w.template global<ThemeState>().set_id(s.appearance.ui_theme() == gs::app::UiTheme::kDark ? ThemeId::Dark
                                                                                          : ThemeId::Light);
  const gs::app::ActionPalette pal = s.action_palette();
  auto sw = [&](PaletteKey k) {
    const auto x = pal.swatch(k);
    return ActionColor{to_slint(x.fill), to_slint(x.ink)};
  };
  auto& dc = w.template global<DataColors>();
  dc.set_fold(sw(PaletteKey::kFold));
  dc.set_check(sw(PaletteKey::kCheck));
  dc.set_call(sw(PaletteKey::kCall));
  dc.set_bet_le25(sw(PaletteKey::kBetLE25));
  dc.set_bet_le50(sw(PaletteKey::kBetLE50));
  dc.set_bet_le80(sw(PaletteKey::kBetLE80));
  dc.set_bet_le125(sw(PaletteKey::kBetLE125));
  dc.set_bet_over(sw(PaletteKey::kBetOver));
  dc.set_allin(sw(PaletteKey::kAllIn));
  // The same scale constructor as the views (value_heat_scale); color_at() depends on palette and kind only.
  auto ramp = [&](gs::app::ViewMode mode, int n) {
    const gs::app::HeatScale scale = gs::app::value_heat_scale(mode, {}, 0, 1, pal.heat);
    auto m = std::make_shared<slint::VectorModel<slint::Color>>();
    for (int i = 0; i < n; ++i) m->push_back(to_slint(scale.color_at(double(i) / double(n - 1))));
    return m;
  };
  dc.set_ev_ramp(ramp(gs::app::ViewMode::kEv, 9));
  dc.set_range_ramp(ramp(gs::app::ViewMode::kRange, 5));
  auto suits = std::make_shared<slint::VectorModel<slint::Color>>();
  for (const auto& c : gs::app::deck_suit_colors(s.appearance.four_colour_deck))
    suits->push_back(to_slint(c));
  dc.set_suits(suits);
}

}  // namespace

App::App(LaunchOptions o, fs::path executable)
    : opt_(std::move(o)),
      exe_(std::move(executable)),
      config_dir_(opt_.config_dir.empty() ? gs::app::settings_dir() : opt_.config_dir),
      model_((seed_library_root(opt_, app_paths(opt_, exe_).settings_file), app_paths(opt_, exe_)),
             [](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); }, opt_.engine_id) {
  // The launch overrides (--engine, --backend, --threads, --target, --max-iters, --measure) reach every
  // window's Build and Go through the Workspace (WorkspaceEnv).
  model_.customize_env = [this](gs::app::WorkspaceEnv& e) {
    e.force_engine_id = true;  // --engine (default hu_postflop) runs every document
    e.preflop_engine_id = opt_.preflop_engine_id;  // MC7: preflop spots (empty: default_preflop_engine)
    e.adjust_options = [this](gs::api::EngineOptions& eo) {
      if (opt_.threads > 0) eo.threads = opt_.threads;
      if (opt_.perf) eo.perf = *opt_.perf;
      if (opt_.backend) {
        auto j = nlohmann::json::parse(eo.engine_json.empty() ? "{}" : eo.engine_json, nullptr, false);
        if (!j.is_object()) j = nlohmann::json::object();
        j["backend"] = *opt_.backend;
        eo.engine_json = j.dump();
      }
    };
    e.adjust_targets = [this](gs::api::Targets& t) {
      if (opt_.target) t.target_metric = *opt_.target;
      if (opt_.max_iters) t.max_iterations = opt_.max_iters;
      if (opt_.measure_s > 0 && !opt_.target) {  // keep solving through the measurement window
        t.target_metric = 0.001;
        t.max_iterations = 0;
        t.max_seconds = opt_.measure_delay_s + opt_.measure_s + 30;
      }
    };
  };
  model_.on_settings_applied = [this](gs::app::Workspace& w) {
    if (Document* d = find_document(&w)) d->apply_settings();
  };
  model_.on_recent_changed = [this] { refresh_dynamic_menus(); };
  model_.on_favorites_changed = [this] {
    refresh_dynamic_menus();
    fill_favorites_window();
  };
  model_.on_solution_file_used = [this](const fs::path& p) {
    if (library_) library_->on_solution_file_used(p);
  };
  // UA2: the exact-solve lookups by spot key read the Library window's store (the model opens its own before it).
  model_.library_store = [this] { return library_ ? library_->store_ref() : gs::app::StoreRef{}; };
  model_.load();
  for (const auto& e : model_.load_errors()) std::fprintf(stderr, "isolver-gui: %s\n", e.c_str());
  dialogs_ = make_file_dialogs(opt_.file_dialog);
  library_ = std::make_unique<LibraryController>(*this);
  reload_templates_and_ranges();
  am_file_ = std::make_shared<slint::VectorModel<MenuEntry>>();
  am_file_->push_back(catalog_entry("file.new"));
  am_file_->push_back(catalog_entry("file.open"));
  am_recent_ = std::make_shared<slint::VectorModel<MenuEntry>>();
  am_window_ = std::make_shared<slint::VectorModel<MenuEntry>>();
  am_window_->push_back(catalog_entry("window.minimize"));
  if (gs::app::feature_available(gs::app::Feature::kLibraryWindow))
    am_window_->push_back(catalog_entry("window.library"));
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
  *alive_ = false;
  set_inapp_dialog_setup(nullptr);
  install_open_url_handler(nullptr);
  install_quit_handler(nullptr);
  auto_quit_timer_.stop();
  model_.on_settings_applied = nullptr;
  model_.on_recent_changed = nullptr;
  model_.on_favorites_changed = nullptr;
  model_.on_solution_file_used = nullptr;
  quitting_ = true;  // document_closed must not start a quit (or rewrite the session) from here
  trainer_.reset();
  library_.reset();
  // close_now detaches each Workspace before the AppModel goes; document_closed moves the document out of
  // docs_, so walk a copy.
  for (Document* d : documents()) d->close_now();
  closing_.clear();
  docs_.clear();
  model_.registry().clear_cache();
}

void App::start() {
  install_open_files_handler([this](std::vector<fs::path> files) {
    for (const auto& f : files) {
      event("open-files:" + f.string());
      open_path(f);
    }
  });
  install_open_url_handler([this](std::string url) {
    event("open-url:" + url);
    open_url(url);
  });
  install_quit_handler([this] {
    event("quit-apple-event");
    if (dry_run) return;
    request_quit();
  });
  // Start the background Library Store scan once the main-thread event loop is running (macOS requires
  // winit's EventLoop to be initialized on the main thread before any worker calls invoke_from_event_loop).
  {
    std::weak_ptr<bool> alive = alive_;
    slint::Timer::single_shot(std::chrono::milliseconds(0), [this, alive] {
      if (!alive.expired() && library_) library_->start();
    });
  }
  // The files and links asked for; else the session to restore (Settings ▸ Files ▸ reopen documents); else the
  // untitled window on File ▸ New's game chooser (UA3, unified_app.md §3.6).
  LaunchRequest r;
  r.files = opt_.files;
  r.urls = opt_.urls;
  if (opt_.restore_state) r.restore = model_.documents_to_reopen();
  r.restore_state = opt_.restore_state;
  r.game = opt_.new_game;
  r.defer_untitled = opt_.defer_untitled;
  r.offer_recovery = true;
  last_launch_ = launch(r);
  if (opt_.auto_quit_s > 0) {
    auto_quit_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(int64_t(opt_.auto_quit_s * 1000)),
                           [this] {
                             std::fprintf(stderr, "isolver-gui: auto-quit after %.1f s\n", opt_.auto_quit_s);
                             quit_now(exit_code_);
                           });
  }
}

gs::app::LaunchPlan App::launch(const LaunchRequest& r) {
  bool opened = false;
  for (const auto& f : r.files) opened = open_path(f) != nullptr || opened;
  for (const auto& u : r.urls) opened = open_url(u) != nullptr || opened;
  const bool asked = !r.files.empty() || !r.urls.empty();
  bool restored = false;
  if (!asked) {
    restoring_ = true;
    for (const auto& f : r.restore) restored = open_path(f) != nullptr || restored;
    restoring_ = false;
  }
  gs::app::LaunchInputs in;
  in.files_or_urls = opened;
  in.restored = restored;
  // A file or link asked for that did not open (or a link still being looked up): the default window, as before
  // UA3, with the error on its status line; no chooser.
  in.restore_state = r.restore_state && !asked;
  in.forced = r.game;
  in.last = last_game();
  in.show_chooser = settings().files.show_game_chooser;
  in.recovery_offered = r.offer_recovery && !model_.recoveries().empty();
  const gs::app::LaunchPlan plan = gs::app::plan_launch(in);
  auto open = [this, plan] {
    Document* d = new_game(plan.kind, /*remember=*/false);
    if (!d) d = new_spot();
    if (d && plan.chooser) d->show_game_chooser(plan.kind, /*launch_window=*/true);
    event(std::string("launch-window:") + std::string(gs::app::game_key(plan.kind)) +
          (plan.chooser ? ":chooser" : ""));
  };
  auto go = [this, open, defer = r.defer_untitled] {
    if (defer) {
      // Documents the OS hands over at launch (macOS Apple Events) replace the untitled window.
      when_launched([this, open] {
        if (docs_.empty() && !quitting_) open();
      });
    } else {
      open();
    }
  };
  std::function<void(bool)> then;
  if (plan.untitled && plan.after_recovery)
    then = [this, go](bool recovered) {
      if (quitting_) return;
      if (recovered) {
        event("launch-window:recovered");  // the restored documents are the launch's windows
        return;
      }
      go();
    };
  // The question is asked whatever opened; only the untitled window waits for it.
  const bool waiting = r.offer_recovery && offer_recovery(then);
  if (plan.untitled && !(plan.after_recovery && waiting)) go();
  return plan;
}

int App::run() {
  slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
  return exit_code_;
}

// Crash recovery (gui.md §3.8): copies of edited documents left by a previous run that did not quit.
bool App::offer_recovery(std::function<void(bool restored)> then) {
  const auto entries = model_.recoveries();
  if (entries.empty()) return false;
  ConfirmSpec c;
  c.message = "iSolver did not quit normally. Restore the unsaved changes of " +
              std::to_string(entries.size()) + (entries.size() == 1 ? " document?" : " documents?");
  std::string names;
  for (const auto& e : entries)
    names += (names.empty() ? "" : ", ") +
             (e.original.empty() ? std::string("Untitled") : fs::path(e.original).filename().string());
  c.detail = names + ". Discard deletes the copies; Cancel keeps them for the next launch.";
  c.accept = "Restore";
  c.destructive = "Discard";
  std::weak_ptr<bool> alive = alive_;
  confirm(c, [this, alive, entries, then](DialogChoice a) {
    if (alive.expired()) return;
    bool restored = false;
    if (a != DialogChoice::kCancel)
      for (const auto& e : entries) {
        if (a == DialogChoice::kDestructive) {
          gs::app::discard_recovery(e);
          continue;
        }
        gs::api::Status st;
        if (auto* w = model_.restore_recovery(e, &st))
          restored = add_document(w) != nullptr || restored;
        else
          open_failed(e.copy, st);
      }
    if (then) then(restored);
  });
  return true;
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

Document* App::find_document(const gs::app::Workspace* ws) const {
  for (const auto& d : docs_)
    if (d->workspace() == ws) return d.get();
  return nullptr;
}

void App::note_activated(Document& d) {
  front_serial_ = d.serial();
  if (!d.workspace()) return;
  const bool was_parked = d.workspace()->parked() || d.workspace()->parking();
  std::vector<gs::app::Workspace*> parked;
  model_.registry().activate(d.workspace(), &parked);
  if (was_parked) d.refresh_parked_view();
  for (gs::app::Workspace* pw : parked)
    if (Document* pd = find_document(pw)) pd->refresh_parked_view();
}

void App::enforce_registry_budget(Document* active) {
  const auto parked = model_.registry().enforce_budget(active ? active->workspace() : nullptr);
  for (gs::app::Workspace* pw : parked)
    if (Document* pd = find_document(pw)) pd->refresh_parked_view();
}

bool App::any_document_saving() const {
  return std::any_of(docs_.begin(), docs_.end(), [](const auto& d) { return d->saving_solution(); });
}

Document* App::add_document(gs::app::Workspace* ws, std::optional<gs::app::WindowFrame> at) {
  auto d = std::make_unique<Document>(*this, *ws, next_serial_++);
  push_theme_and_data_colors(*d->window(), settings());
  Document* p = d.get();
  docs_.push_back(std::move(d));
  // The last closed Spot window's frame (UiStateStore "spot"), cascaded while another window sits there.
  std::optional<gs::app::WindowFrame> frame;
  if (opt_.restore_state) frame = model_.ui_state().frame("spot");
  if (at && at->valid()) {
    frame = at;  // UA3: in place of the launch window it replaces
  } else if (frame && frame->valid()) {
    for (int n = 1; n < 12; ++n) {
      const bool taken = std::any_of(docs_.begin(), docs_.end(), [&](const auto& o) {
        if (o.get() == p) return false;
        const auto f = o->current_frame();
        return std::abs(f.x - frame->x) < 8 && std::abs(f.y - frame->y) < 8;
      });
      if (!taken) break;
      frame = gs::app::cascade(*model_.ui_state().frame("spot"), n);
    }
  }
  p->show(frame);
  if (!pending_open_error_.empty()) {
    p->set_status(pending_open_error_);
    pending_open_error_.clear();
  }
  front_serial_ = p->serial();
  refresh_dynamic_menus();
  event("opened:" + p->display_name());
  return p;
}

void App::open_failed(const fs::path& p, const gs::api::Status& st) {
  const std::string msg =
      "Cannot open " + p.filename().string() + ": " + (st.message.empty() ? "failed" : st.message);
  std::fprintf(stderr, "isolver-gui: %s\n", msg.c_str());
  event("open-failed:" + msg);
  if (auto* f = frontmost())
    f->set_status(msg);
  else
    pending_open_error_ = msg;
}

Document* App::open_path(const fs::path& p) {
  std::error_code ec;
  const fs::path abs = fs::absolute(p, ec);
  if (gs::app::Workspace* w = model_.find(abs))
    if (Document* d = find_document(w)) {
      d->window()->show();  // bring it forward
      note_activated(*d);
      model_.open(abs);  // Open Recent: used again
      return d;
    }
  if (!fs::exists(abs, ec)) {
    open_failed(abs, {gs::api::Code::kNotFound, "no such file", ""});
    return nullptr;
  }
  gs::api::Status st;
  gs::app::Workspace* w = model_.open(abs, &st);
  if (!w) {
    open_failed(abs, st);
    return nullptr;
  }
  Document* d = add_document(w);
  // UA3: a file the user opens is the game used last (a restored session is not a choice).
  if (d && !restoring_) remember_game(d->game_kind());
  return d;
}

Document* App::new_spot() {
  return add_document(model_.new_window(gs::app::default_spot_document(model_.paths().templates_dir)));
}

Document* App::new_from_template(size_t index) {
  if (index >= templates_.size()) return nullptr;
  gs::api::Status st;
  gs::app::Workspace* w = model_.new_from_template(templates_[index].path, &st);
  if (!w) {
    open_failed(templates_[index].path, st);
    return nullptr;
  }
  Document* d = add_document(w);
  if (d) remember_game(d->game_kind());  // UA3: New from Template is a game chosen too
  return d;
}

Document* App::new_preflop(const std::string& key) {
  const gs::app::PreflopPreset* p = gs::app::find_preflop_preset(key);
  if (!p) return nullptr;
  Document* d = add_document(model_.new_window(gs::app::preflop_document(p->setup)));
  if (d) remember_game(gs::app::GameKind::kPreflop);  // UA3
  return d;
}

// ---- UA3: File ▸ New by game (unified_app.md §3.6) -----------------------------------------------------------

Document* App::new_game(gs::app::GameKind kind, bool remember) {
  std::optional<gs::app::SpotDocument> doc = gs::app::new_game_document(kind, model_.paths().templates_dir);
  if (!doc) return nullptr;
  Document* d = add_document(model_.new_window(std::move(*doc)));
  if (d && remember) remember_game(kind);
  return d;
}

void App::remember_game(gs::app::GameKind kind) {
  if (!opt_.restore_state) return;  // --no-restore: nothing recorded
  const std::string before = model_.ui_state().last_new_game();
  gs::app::set_last_game(model_.ui_state(), kind);
  if (model_.ui_state().last_new_game() != before) {
    save_ui_state();  // the next launch reads it, also after a crash
    if (settings_win_) fill_settings_window();  // Settings ▸ Files shows it
  }
}

void App::choose_new_game(Document* from) {
  Document* d = from && !from->closing() && from->workspace() ? from : frontmost();
  if (d && (d->closing() || !d->workspace())) d = nullptr;
  const gs::app::GameKind pre = last_game().value_or(gs::app::kDefaultGame);
  if (!d) {  // no document window to show it over (File ▸ New from an app window's menu): a launch-style window
    d = new_game(pre, /*remember=*/false);
    if (d) d->show_game_chooser(pre, /*launch_window=*/true);
    return;
  }
  d->window()->show();
  note_activated(*d);
  // A launch window still pristine keeps its role: another game replaces it.
  d->show_game_chooser(pre, d->launch_window() && d->pristine());
}

void App::game_chosen(Document& from, gs::app::GameKind kind, bool launch_window) {
  if (launch_window && from.pristine()) {
    if (from.game_kind() == kind) {  // Return on the preselected game: this window is it
      remember_game(kind);
      event(std::string("game-chosen:") + std::string(gs::app::game_key(kind)) + ":kept");
      return;
    }
    // Another game: its window takes the launch window's place (opened first: the app quits with its last window).
    std::optional<gs::app::SpotDocument> doc = gs::app::new_game_document(kind, model_.paths().templates_dir);
    if (!doc) return;
    const gs::app::WindowFrame at = from.current_frame();
    Document* d = add_document(model_.new_window(std::move(*doc)), at);
    if (!d) return;
    remember_game(kind);
    event(std::string("game-chosen:") + std::string(gs::app::game_key(kind)) + ":replaced");
    from.close_now();
    return;
  }
  if (new_game(kind)) event(std::string("game-chosen:") + std::string(gs::app::game_key(kind)) + ":new");
}

Document* App::edit_as_new(Document& from) {
  if (!from.workspace()) return nullptr;
  return add_document(model_.edit_as_new(*from.workspace()));
}

Document* App::apply_route_result(const std::string& label, gs::app::Workspace* ws, bool created,
                                  const gs::api::Status& st) {
  if (!st.ok() || !ws) {
    const std::string msg = label + ": " + (st.message.empty() ? "failed" : st.message);
    event("route-failed:" + msg);
    if (auto* f = frontmost())
      f->set_status(msg);
    else
      pending_open_error_ = msg;
    return nullptr;
  }
  Document* d = created ? add_document(ws) : find_document(ws);
  if (!d) d = add_document(ws);
  if (d) {
    d->window()->show();
    note_activated(*d);
    d->apply_settings();  // re-sync view & node after navigation
  }
  return d;
}

Document* App::route_link_nonblocking(const std::string& label, const gs::app::DeepLink& link) {
  gs::app::DeepLinkRouter router(model_, library_ ? library_->store() : nullptr);
  const auto r = router.route_link(link, /*allow_rescan=*/false);
  if (!r.needs_rescan) return apply_route_result(label, r.workspace, r.opened_new_window, r.status);
  if (auto* f = frontmost()) f->set_status("Searching library for solution...");
  std::weak_ptr<bool> alive = alive_;
  const fs::path root = model_.library_root();
  gs::app::StoreRef store = library_ ? library_->store_ref() : gs::app::StoreRef{};
  std::thread([this, alive, label, link, root, store = std::move(store)]() mutable {
    gs::api::set_current_thread_class(gs::api::kQueryThreadClass);
    auto resolved = gs::app::DeepLinkRouter::resolve_solution_file_off_thread(link.solution_id, link.file_hint, root,
                                                                              std::move(store), link.trusted_hint);
    slint::invoke_from_event_loop([this, alive, label, link, resolved = std::move(resolved)]() mutable {
      if (alive.expired() || quitting_) return;
      if (!resolved) {
        apply_route_result(
            label, nullptr, false,
            {gs::api::Code::kNotFound, "solution not found in library (" + link.solution_id + ")", link.solution_id});
        return;
      }
      const bool existed = model_.find(*resolved) != nullptr;
      gs::api::Status st;
      gs::app::Workspace* ws = model_.open_at(*resolved, link.path, link.view, &st);
      apply_route_result(label, ws, ws != nullptr && !existed, st);
      if (library_) library_->model().rescan();
    });
  }).detach();
  return nullptr;
}

Document* App::open_url(std::string_view url) {
  gs::api::Status st;
  const auto link = gs::app::parse_deep_link(url, &st);
  if (!link) return apply_route_result("Link", nullptr, false, st);
  return route_link_nonblocking("Link", *link);
}

Document* App::open_favorite(size_t index) {
  const auto& favs = model_.favorites().items();
  if (index >= favs.size()) return nullptr;
  const auto& fav = favs[index];
  gs::app::DeepLink d;
  d.kind = gs::app::DeepLink::Kind::kOpen;
  d.solution_id = fav.solution_id;
  d.file_hint = fav.file;
  d.trusted_hint = true;  // the app's own record
  d.path = fav.path.empty() ? "-" : fav.path;
  if (!fav.view.empty()) d.view = gs::app::decode_link_view(fav.view);
  return route_link_nonblocking("Favorite", d);
}

Document* App::continue_solution_path(const fs::path& file, std::string known_spot_json) {
  gs::api::Status st;
  gs::app::Outcome o;
  gs::app::Workspace* w = model_.continue_solution_file(file, &st, std::move(known_spot_json), &o);
  if (!w) {
    open_failed(file, st);
    return nullptr;
  }
  Document* d = add_document(w);
  if (d && o.kind == gs::app::Outcome::Kind::kPrompt) d->handle_outcome(o);  // the memory preflight's question
  return d;
}

Document* App::open_spot_document(gs::app::SpotDocument doc) {
  return add_document(model_.new_window(std::move(doc)));
}

// ---- UA2: a blueprint's heads-up flop solved exactly (unified_app.md §3.5) --------------------------------

void App::exact_command(std::string_view id, Document& from) {
  gs::app::Workspace* ws = from.workspace();
  if (!ws) return;
  note_activated(from);
  std::weak_ptr<bool> alive = alive_;
  const std::string label = id == "analysis.solve_exact"     ? "Solve This Flop Exactly"
                            : id == "analysis.from_blueprint" ? "From Blueprint"
                                                              : "Solve Further";
  auto done = [this, alive, ws, label](const gs::app::AppModel::ExactResult& r) {
    if (!alive.expired()) exact_result(ws, label, r);
  };
  event("exact-command:" + std::string(id));
  if (id == "analysis.solve_exact")
    model_.solve_flop_exactly(*ws, done);
  else if (id == "analysis.from_blueprint")
    model_.open_blueprint_of(*ws, done);
  else if (id == "analysis.solve_further")
    model_.solve_further(*ws, done);
}

void App::exact_result(const gs::app::Workspace* from, const std::string& label,
                       const gs::app::AppModel::ExactResult& r) {
  // Every window the model made gets its document, also when its Build failed (it says why).
  Document* d = nullptr;
  if (r.window) {
    d = find_document(r.window);
    if (!d) {
      d = add_document(r.window);
    } else {
      d->window()->show();
      note_activated(*d);
      d->apply_settings();  // the node it was moved to
    }
  }
  const std::string msg = !r.message.empty() ? r.message
                          : r.status.ok()    ? std::string()
                                             : label + ": " + (r.status.message.empty() ? "failed" : r.status.message);
  if (!r.status.ok()) event("exact-failed:" + msg);
  if (d) {
    if (r.outcome.kind == gs::app::Outcome::Kind::kPrompt || r.outcome.kind == gs::app::Outcome::Kind::kNeedsPath)
      d->handle_outcome(r.outcome);  // the memory preflight's question
    if (!msg.empty()) d->set_status(msg);
    d->sync_link_bar();
    event("exact:" + label + ":" + d->display_name() + (r.created ? ":new" : "") + (r.solving ? ":solving" : ""));
  } else if (Document* src = find_document(from); src && !msg.empty()) {
    src->set_status(msg);
  }
}

void App::add_node_favorite(Document& from) {
  if (!from.workspace()) return;
  if (!model_.add_favorite(*from.workspace())) {
    from.set_status("Save the solution first to add a favorite");
    return;
  }
  from.set_status("Added favorite: " + from.workspace()->favorite_title());
  event("favorite-added:node");
}

void App::add_spot_favorite(Document& from) {
  if (!from.workspace()) return;
  if (!model_.add_spot_favorite(*from.workspace())) {
    from.set_status("Save the solution first to add a favorite");
    return;
  }
  from.set_status("Added spot favorite: " + from.workspace()->document().display_name());
  event("favorite-added:spot");
}

void App::open_with_dialog(Document* parent) {
  DialogRequest r;
  r.kind = DialogKind::kOpen;
  r.title = "Open";
  r.directory = library_folder(gs::app::LibraryFolder::kTrees);
  r.filters = {{"iSolver documents", {"ispot", "isol", "json"}}};
  r.parent = parent ? &parent->window()->window() : nullptr;
  std::weak_ptr<bool> alive = alive_;
  dialogs_->run(r, [this, alive](std::optional<fs::path> p) {
    if (!alive.expired() && p) open_path(*p);
  });
}

void App::save_ui_state() {
  std::string err;
  if (!model_.ui_state().save(&err)) std::fprintf(stderr, "isolver-gui: window state: %s\n", err.c_str());
}

void App::document_closed(Document& d, gs::app::Workspace* ws) {
  auto it = std::find_if(docs_.begin(), docs_.end(), [&](const auto& x) { return x.get() == &d; });
  if (it == docs_.end()) return;
  if (opt_.restore_state && d.frame_at_close().valid())
    model_.ui_state().set_frame("spot", d.frame_at_close());
  if (ws) model_.close_window(ws);  // remembers the document's node, view and panels
  closing_.push_back(std::move(*it));
  docs_.erase(it);
  if (!quitting_) {
    // The session is what is open now (Quit records it before closing the windows).
    std::vector<fs::path> open;
    for (const auto& x : docs_)
      if (!x->file().empty()) open.push_back(x->file());
    model_.ui_state().set_open_documents(std::move(open));
  }
  save_ui_state();
  // Destroy after the current callback returns (we are inside one of the document's own handlers). Posted to
  // the event loop's queue, not a 0 ms timer: Slint 1.19's TimerList::activate_expired still runs a timer that
  // an earlier callback of the same pass removed, so destroying the document's timers (and its window's) from
  // inside a timer pass could run them on freed memory (gui_s2_u3.md §6, gui_s2_u4b.md; S2 integration).
  std::weak_ptr<bool> alive = alive_;
  slint::invoke_from_event_loop([this, alive] {
    if (!alive.expired()) closing_.clear();
  });
  event("document-closed");
  refresh_dynamic_menus();
  // The app quits with its last document window (also on macOS, a deviation from the Mac convention:
  // without a window there is no menu bar to reopen one from; gui_s1_shell.md).
  if (docs_.empty() && !quitting_) quit_now(exit_code_);
}

// ---- Commands --------------------------------------------------------------------------------------------

bool App::is_app_command(std::string_view id) {
  return id.starts_with("app.") || id == "file.new" || id == "file.open" || id.starts_with("file.recent") ||
         id.starts_with("file.template:") || id.starts_with("file.preflop:") || id == "file.ranges_folder" ||
         id == "fav.manage" || id.starts_with("fav.open:") || id == "analysis.trainer" || id == "window.library" ||
         id == "help.shortcuts" || id == "help.numbers" || id.starts_with("window.doc:");
}

void App::app_command(std::string_view id, Document* from) {
  if (from) note_activated(*from);
  if (id == "app.quit") {
    request_quit();
  } else if (id == "app.settings") {
    show_settings();
  } else if (id == "app.about") {
    show_about();
  } else if (id == "app.theme.light" || id == "app.theme.dark") {  // L1: Settings ▸ Theme / Appearance
    auto s = settings();
    s.appearance.theme = id == "app.theme.dark" ? gs::app::UiTheme::kDark : gs::app::UiTheme::kLight;
    if (!(s == settings()))
      set_settings(s);  // every window's apply_settings() redraws, the radio items with it
    else
      for (const auto& d : docs_) d->apply_theme_menu();  // the clicked item toggled itself: set it back
  } else if (id == "file.new") {
    choose_new_game(from);  // UA3: the game chooser
  } else if (id == "file.open") {
    open_with_dialog(from);
  } else if (id == "file.recent.clear") {
    model_.recent().clear();
    model_.recent().save();
    refresh_dynamic_menus();
  } else if (id.starts_with("file.recent:")) {
    const auto& items = model_.recent().items();
    const size_t i = size_t(std::atoi(std::string(id.substr(12)).c_str()));
    if (i < items.size()) open_path(items[i].path);
  } else if (id.starts_with("file.template:")) {
    new_from_template(size_t(std::atoi(std::string(id.substr(14)).c_str())));
  } else if (id.starts_with("file.preflop:")) {  // MC7: File ▸ New from Template ▸ Preflop: …
    new_preflop(std::string(id.substr(13)));
  } else if (id == "file.ranges_folder") {
    const fs::path dir = library_folder(gs::app::LibraryFolder::kRanges);
    std::error_code ec;
    fs::create_directories(dir, ec);
    reveal_in_file_manager(dir);
  } else if (id == "fav.manage") {
    show_favorites();
  } else if (id.starts_with("fav.open:")) {
    open_favorite(size_t(std::atoi(std::string(id.substr(9)).c_str())));
  } else if (id == "window.library") {
    show_library();
  } else if (id == "analysis.trainer") {
    open_trainer();
  } else if (id == "help.shortcuts") {
    show_shortcuts();
  } else if (id == "help.numbers") {
    show_numbers();
  } else if (id.starts_with("window.doc:")) {
    const int serial = std::atoi(std::string(id.substr(11)).c_str());
    for (const auto& d : docs_)
      if (d->serial() == serial) {
        d->window()->show();
        note_activated(*d);
      }
  }
}

void App::reload_templates_and_ranges() {
  templates_ = gs::app::list_templates(model_.paths().templates_dir, model_.library_root());
  ranges_.clear();
  const std::function<void(const std::vector<gs::app::RangeEntry>&, const std::string&)> walk =
      [&](const std::vector<gs::app::RangeEntry>& entries, const std::string& prefix) {
        for (const auto& e : entries) {
          if (e.folder)
            walk(e.children, prefix + e.title + " / ");
          else
            ranges_.push_back({prefix + e.title, e.path});
        }
      };
  walk(gs::app::list_ranges(model_.library_root()), "");
}

void App::reload_library() {
  reload_templates_and_ranges();
  refresh_dynamic_menus();
  for (const auto& d : docs_)  // every window's Trees list (L3)
    if (!d->closing())
      if (auto* t = d->tree_tab()) t->reload_configs();
}

void App::refresh_dynamic_menus() {
  std::vector<DynamicItem> templates, recent, ranges, favorites, windows;
  for (size_t i = 0; i < templates_.size(); ++i) templates.push_back({"file.template:" + std::to_string(i), templates_[i].title});
  for (const auto& p : gs::app::preflop_presets())  // MC7: the preflop presets (equal stacks)
    templates.push_back({"file.preflop:" + p.key, "Preflop: " + p.title});
  const auto titles = model_.recent().titles();
  for (size_t i = 0; i < titles.size(); ++i)
    recent.push_back({"file.recent:" + std::to_string(i), titles[i]});
  for (size_t i = 0; i < ranges_.size(); ++i)
    ranges.push_back({"file.range:" + std::to_string(i), ranges_[i].title});
  if (ranges.empty()) ranges.push_back({"file.range.none", "No Ranges in the Library", false});
  const auto& favs = model_.favorites().items();
  for (size_t i = 0; i < favs.size(); ++i)
    favorites.push_back({"fav.open:" + std::to_string(i), favs[i].title});
  for (const auto& d : docs_) {
    if (d->closing()) continue;
    DynamicItem w{"window.doc:" + std::to_string(d->serial()), d->display_name()};
    w.checkable = true;
    windows.push_back(std::move(w));
  }
  for (const auto& d : docs_) {
    if (d->closing()) continue;
    d->set_dynamic_menus(templates, recent, ranges, favorites, windows);
    d->refresh_menus();
  }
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
  push_theme_and_data_colors(w, settings());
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

fs::path App::library_folder(gs::app::LibraryFolder which) const {
  return gs::app::library_folder(model_.library_root(), which);
}

void App::report(const std::string& line) {
  std::printf("%s\n", line.c_str());
  std::fflush(stdout);
  if (!opt_.report.empty()) std::ofstream(opt_.report, std::ios::app) << line << "\n";
}

// ---- Confirmation ----------------------------------------------------------------------------------------

void App::confirm(const ConfirmSpec& spec, std::function<void(DialogChoice)> done) {
  if (confirm_done_) {  // one question at a time
    confirm_queue_.emplace_back(spec, std::move(done));
    return;
  }
  if (!confirm_) {
    confirm_ = ConfirmDialog::create();
    attach_app_menus(**confirm_, [this] { answer_confirm(DialogChoice::kCancel); });
    (*confirm_)->on_answered([this](int a) { answer_confirm(DialogChoice(a)); });
    (*confirm_)->window().on_close_requested([this] {
      answer_confirm(DialogChoice::kCancel);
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

void App::answer_confirm(DialogChoice a) {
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

bool App::last_open(const Document& d, const std::vector<Document*>& docs) {
  for (const Document* x : docs)
    if (x != &d && !x->closing()) return false;
  return true;
}

bool App::close_asks_quit(const Document& d) {
  if (quitting_ || quit_cancels_build_ || !model_.abstraction_builds().busy() || !last_open(d, documents()))
    return false;
  event("close-asks-quit");
  quit_from_close_ = true;
  request_quit();
  return true;
}

void App::request_quit() {
  const bool from_close = std::exchange(quit_from_close_, false);
  if (confirm_done_ && confirm_) {  // a question is open: answer it first
    (*confirm_)->show();
    event("quit-deferred");
    return;
  }
  if (quitting_) return;
  // UA7 (ua7.md §3.3): a card abstraction build runs in the app; quitting cancels it, so ask first.
  if (model_.abstraction_builds().busy() && !quit_cancels_build_) {
    ConfirmSpec s;
    s.message = "Quit and cancel the card abstraction build?";
    s.detail = std::string(from_close ? "Closing the last window quits iSolver. " : "") + "\"" +
               model_.abstraction_builds().snapshot().name +
               "\" is being built. Nothing of it is kept; it can be built again later.";
    s.accept = "Quit";
    s.destructive = "";
    s.cancel = "Keep Building";
    std::weak_ptr<bool> alive = alive_;
    confirm(s, [this, alive](DialogChoice c) {
      if (alive.expired()) return;
      if (c != DialogChoice::kAccept) {
        event("quit-cancelled");
        return;
      }
      quit_cancels_build_ = true;
      request_quit();
    });
    return;
  }
  quitting_ = true;
  // The session to restore: every document open now (before the close guard closes them one by one).
  if (!model_.save_state())
    std::fprintf(stderr, "isolver-gui: saving the session: %s\n", model_.last_error().c_str());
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
    if (!d || d->closing()) continue;
    d->window()->show();
    std::weak_ptr<bool> alive = alive_;
    d->request_close([this, alive, rest = serials](bool closed) {
      if (alive.expired()) return;
      if (!closed) {
        quitting_ = false;  // the user cancelled (or a save failed): stop quitting
        quit_cancels_build_ = false;  // UA7: ask again next time
        event("quit-cancelled");
        return;
      }
      // Next turn: we are inside the closed document's callback.
      slint::Timer::single_shot(std::chrono::milliseconds(0), [this, alive, rest] {
        if (!alive.expired() && quitting_) quit_next(rest);
      });
    });
    return;
  }
  quit_now(exit_code_);
}

void App::quit_now(int exit_code) {
  exit_code_ = exit_code;
  if (!quitting_) {
    quitting_ = true;
    model_.save_state();
  }
  for (const auto& d : documents()) d->close_now();
  hide_app_windows();
  save_ui_state();
  if (confirm_) (*confirm_)->hide();
  slint::quit_event_loop();
}

void App::hide_app_windows() {
  if (settings_win_) (*settings_win_)->hide();
  if (about_) (*about_)->hide();
  if (shortcuts_) (*shortcuts_)->hide();
  if (numbers_) (*numbers_)->hide();
  if (favorites_win_) (*favorites_win_)->hide();
  if (library_) library_->hide();
  if (trainer_) trainer_->hide();
}

void App::attach_library_menus(LibraryWindow& w, std::function<void()> close) {
  attach_app_menus(w, std::move(close));
}

void App::push_theme_to_window(LibraryWindow& w, const gs::app::Settings& s) {
  push_theme_and_data_colors(w, s);
}

void App::attach_tree_editor_menus(TreeEditorWindow& w, std::function<void()> close) {
  attach_app_menus(w, std::move(close));
}

void App::push_theme_to_window(TreeEditorWindow& w, const gs::app::Settings& s) {
  push_theme_and_data_colors(w, s);
}

void App::attach_preflop_tree_editor_menus(PreflopTreeEditorWindow& w, std::function<void()> close) {
  attach_app_menus(w, std::move(close));
}

void App::push_theme_to_window(PreflopTreeEditorWindow& w, const gs::app::Settings& s) {
  push_theme_and_data_colors(w, s);
}

void App::attach_runouts_menus(RunoutsWindow& w, std::function<void()> close) {
  attach_app_menus(w, std::move(close));
}

void App::push_theme_to_window(RunoutsWindow& w, const gs::app::Settings& s) {
  push_theme_and_data_colors(w, s);
}

void App::attach_trainer_menus(TrainerWindow& w, std::function<void()> close) {
  attach_app_menus(w, std::move(close));
}

void App::push_theme_to_window(TrainerWindow& w, const gs::app::Settings& s) {
  push_theme_and_data_colors(w, s);
}

TrainerController* App::open_trainer() {
  if (!trainer_) trainer_ = std::make_unique<TrainerController>(*this);
  trainer_->show();
  return trainer_.get();
}

slint::ComponentHandle<LibraryWindow>* App::library_window() {
  return library_ ? library_->window() : nullptr;
}

void App::show_library() {
  if (library_) library_->show();
}

void App::show_favorites() {
  if (!favorites_win_) {
    favorites_win_ = FavoritesWindow::create();
    auto& w = **favorites_win_;
    attach_app_menus(w, [this] { (*favorites_win_)->hide(); });
    w.on_select_item([this](int idx) {
      if (!favorites_win_) return;
      auto& fw = **favorites_win_;
      const auto& items = model_.favorites().items();
      if (idx < 0 || size_t(idx) >= items.size()) {
        fw.set_selected(-1);
        fw.set_rename_text(ss(""));
        return;
      }
      fw.set_selected(idx);
      fw.set_rename_text(ss(items[size_t(idx)].title));
      fw.set_status_text(ss(""));
    });
    w.on_open_item([this](int idx) {
      if (idx >= 0) open_favorite(size_t(idx));
    });
    w.on_rename_item([this](int idx, slint::SharedString title) {
      if (idx < 0) return;
      if (model_.rename_favorite(size_t(idx), std::string(title)) && favorites_win_) {
        (*favorites_win_)->set_status_text(ss("Renamed favorite"));
      }
    });
    w.on_copy_link_item([this](int idx) {
      const auto& items = model_.favorites().items();
      if (idx < 0 || size_t(idx) >= items.size() || !favorites_win_) return;
      const auto& f = items[size_t(idx)];
      const std::optional<gs::app::ViewState> vs =
          f.view.empty() ? std::nullopt : std::optional<gs::app::ViewState>(gs::app::ViewState::decode(f.view));
      const std::string link = gs::app::format_open_link(f.solution_id, fs::path(f.file).filename().string(), f.path, vs);
      (*favorites_win_)->invoke_copy_to_clipboard(ss(link));
      (*favorites_win_)->set_status_text(ss("Copied link: " + link));
      event("favorites:copy-link");
    });
    w.on_delete_item([this](int idx) {
      if (idx < 0) return;
      if (model_.remove_favorite(size_t(idx)) && favorites_win_) {
        (*favorites_win_)->set_status_text(ss("Deleted favorite"));
      }
    });
    w.on_close_window([this] {
      if (favorites_win_) (*favorites_win_)->hide();
    });
  }
  fill_favorites_window();
  (*favorites_win_)->show();
  event("favorites-shown");
}

void App::fill_favorites_window() {
  if (!favorites_win_) return;
  auto& w = **favorites_win_;
  const auto& items = model_.favorites().items();
  auto m = std::make_shared<slint::VectorModel<FavoriteRowData>>();
  for (const auto& f : items) {
    FavoriteRowData r{};
    r.title = ss(f.title);
    r.detail = ss(f.path.empty() || f.path == "-" ? "Root (Spot)" : f.path);
    r.file_hint = ss(fs::path(f.file).filename().string());
    m->push_back(std::move(r));
  }
  w.set_items(m);
  int sel = w.get_selected();
  if (sel >= int(items.size())) sel = items.empty() ? -1 : int(items.size()) - 1;
  if (sel < 0 && !items.empty()) sel = 0;
  w.set_selected(sel);
  w.set_rename_text(sel >= 0 && size_t(sel) < items.size() ? ss(items[size_t(sel)].title) : ss(""));
}

// ---- App windows -----------------------------------------------------------------------------------------

void App::show_about() {
  if (!about_) {
    about_ = AboutWindow::create();
    auto& a = **about_;
    attach_app_menus(a, [this] { (*about_)->hide(); });
    const AboutInfo info = about_info();
    a.set_app_name(ss(info.app_name));
    a.set_version(ss(info.version));
    a.set_summary(ss(info.summary));
    a.set_engines(ss("Engine: hu_postflop (heads-up NLHE postflop; backends hybrid and cpu)"));
    std::string build = std::string("UI: Slint ") + SLINT_VERSION_STRING + " (Royalty-free License 2.0)";
#if defined(__clang__)
    build += ", clang " + std::to_string(__clang_major__) + "." + std::to_string(__clang_minor__);
#endif
#ifdef NDEBUG
    build += ", release build";
#else
    build += ", debug build";
#endif
    a.set_build_info(ss(build));
    a.set_license(ss(info.license));
    auto tp = std::make_shared<slint::VectorModel<InfoRow>>();
    for (const auto& n : info.third_party) tp->push_back(InfoRow{ss(n.component), ss(n.detail)});
    a.set_third_party(tp);
    fs::path notices_path, rust_path;
    const std::string full = load_full_notices(exe_, effective_source_dir(GPUSOLVER_SOURCE_DIR), &notices_path, &rust_path);
    a.set_full_notices(ss(full));
    a.set_has_notices_file(!notices_path.empty());
    a.on_open_notices_clicked([notices_path] {
      if (!notices_path.empty()) reveal_in_file_manager(notices_path);
    });
    a.set_credits(ss(info.credits));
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
    w.set_show_layout_setting(gs::app::feature_available(gs::app::Feature::kAdaptiveLayout));
    w.set_show_vertical_browsing_setting(gs::app::feature_available(gs::app::Feature::kVerticalBrowsingCtrl));
    // L4: Settings ▸ Files lists the Save Solution sheet's available modes.
    auto modes = std::make_shared<slint::VectorModel<slint::SharedString>>();
    for (const auto& m : gs::app::save_solution_modes()) modes->push_back(ss(m.name));
    w.set_save_mode_names(modes);
    // The theme is stored only when picked (an unpicked theme follows the default, which L4 changes), so the
    // combo sends the choice itself instead of going through apply_settings_window().
    w.on_theme_picked([this](int i) {
      if (!filling_settings_) app_command(i == 1 ? "app.theme.dark" : "app.theme.light", nullptr);
    });
    // UA3: Settings ▸ Files ▸ the game used last (window state, not settings.json): sent when picked, so a choice made
    // in File ▸ New meanwhile is not written back by another control's apply.
    auto games = std::make_shared<slint::VectorModel<slint::SharedString>>();
    for (const auto& g : gs::app::available_games()) games->push_back(ss(std::string(g.title)));
    w.set_game_names(games);
    w.on_last_game_picked([this](int i) {
      const auto games = gs::app::available_games();
      if (filling_settings_ || i < 0 || size_t(i) >= games.size()) return;
      remember_game(games[size_t(i)].kind);
      event(std::string("settings:last-game:") + std::string(gs::app::game_key(games[size_t(i)].kind)));
    });
    w.on_choose_library([this] {
      DialogRequest r;
      r.kind = DialogKind::kFolder;
      r.title = "Choose the Library Folder";
      r.directory = model_.library_root();
      r.parent = &(*settings_win_)->window();
      dialogs_->run(r, [this](std::optional<fs::path> p) {
        if (!p) return;
        auto s = settings();
        s.files.library_root = p->string();
        set_settings(s);
        fill_settings_window();
      });
    });
    w.on_reveal_library([this] {
      const fs::path root = model_.library_root();
      std::error_code ec;
      fs::create_directories(root, ec);
      reveal_in_file_manager(root);
    });
    w.on_default_library([this] {
      auto s = settings();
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
  const auto& s = settings();
  w.set_theme_index(s.appearance.ui_theme() == gs::app::UiTheme::kDark ? 1 : 0);  // L1: 0 Light, 1 Dark
  w.set_layout_index(int(s.appearance.browser_layout));                         // U8: 0 Auto, 1 Large, 2 Small
  w.set_palette_index(int(s.appearance.palette));  // 0 Classic, 1 Colour-blind, 2 Warm
  w.set_shading_index(int(s.appearance.shading));
  w.set_band_order_index(int(s.appearance.band_order));
  w.set_fill_index(int(s.appearance.cell_fill));
  w.set_normalize_weights(s.appearance.normalize_weights);
  w.set_heat_index(s.appearance.heat_palette == gs::app::HeatScale::Palette::kRedGreen ? 1 : 0);  // L4
  w.set_deck_index(s.appearance.four_colour_deck ? 1 : 0);                                        // L4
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
  w.set_freq_index(int(s.data.frequency_mode));
  w.set_node_id_index(int(s.data.node_id));
  w.set_refresh_index(s.data.refresh_on_hover ? 0 : 1);
  w.set_folded_hands(s.data.show_folded_hands);
  w.set_line_memory(s.data.line_memory);
  w.set_auto_refresh_values(s.data.auto_refresh_values);
  w.set_explorer_eq(s.data.explorer.show_eq);  // U7
  w.set_explorer_ev(s.data.explorer.show_ev);
  // The edges' text only when it says something else (never rewrites what is being typed, valid or not).
  auto edges = [&](const slint::SharedString& text, const std::vector<double>& want) {
    const auto p = gs::app::parse_edges(std::string(text));
    return p ? *p != want : !w.get_explorer_edges_invalid();
  };
  if (edges(w.get_explorer_eq_edges(), s.data.explorer.eq_edges))
    w.set_explorer_eq_edges(slint::SharedString(gs::app::edges_text(s.data.explorer.eq_edges)));
  if (edges(w.get_explorer_ev_edges(), s.data.explorer.ev_edges))
    w.set_explorer_ev_edges(slint::SharedString(gs::app::edges_text(s.data.explorer.ev_edges)));
  {  // size buckets: stored as pot fractions, shown in % of pot
    std::vector<double> pct;
    for (const double e : s.data.bucket_edges) pct.push_back(std::round(e * 1000.0) / 10.0);
    const auto p = gs::app::parse_edges(std::string(w.get_size_bucket_edges()));
    if (p ? *p != pct : !w.get_size_buckets_invalid())
      w.set_size_bucket_edges(slint::SharedString(gs::app::edges_text(pct)));
  }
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
  w.set_save_mode_index(s.files.default_save_mode == gs::api::SaveMode::kFull ? 1 : 0);
  w.set_show_game_chooser(s.files.show_game_chooser);  // UA3
  {
    const gs::app::GameKind last = last_game().value_or(gs::app::kDefaultGame);
    const auto games = gs::app::available_games();
    for (size_t i = 0; i < games.size(); ++i)
      if (games[i].kind == last) w.set_last_game_index(int(i));
  }
  w.set_vertical_index(s.shortcuts.vertical_browsing_ctrl ? 1 : 0);
  w.set_number_keys(s.shortcuts.number_keys_take_actions);
  filling_settings_ = false;
}

void App::apply_settings_window() {
  if (!settings_win_ || filling_settings_) return;
  auto& w = **settings_win_;
  auto s = settings();
  s.appearance.browser_layout = gs::app::BrowserLayoutMode(std::clamp(w.get_layout_index(), 0, 2));  // U8
  s.appearance.palette = gs::app::PalettePreset(std::clamp(w.get_palette_index(), 0, 2));
  s.appearance.shading = gs::app::SizeShading(std::clamp(w.get_shading_index(), 0, 1));
  s.appearance.band_order = gs::app::BandOrder(std::clamp(w.get_band_order_index(), 0, 1));
  s.appearance.cell_fill = gs::app::CellFill(std::clamp(w.get_fill_index(), 0, 4));
  s.appearance.fill_by_weight = s.appearance.cell_fill != gs::app::CellFill::kFull;
  s.appearance.normalize_weights = w.get_normalize_weights();
  // L4: the heat maps and the deck (both existed in the settings file only).
  if (w.get_heat_index() == 1)
    s.appearance.heat_palette = gs::app::HeatScale::Palette::kRedGreen;
  else if (s.appearance.heat_palette == gs::app::HeatScale::Palette::kRedGreen)
    s.appearance.heat_palette = gs::app::HeatScale::Palette::kStandard;
  s.appearance.four_colour_deck = w.get_deck_index() == 1;
  s.data.units = gs::app::Units(std::clamp(w.get_units_index(), 0, 2));
  s.data.frequency_mode = gs::app::FrequencyMode(std::clamp(w.get_freq_index(), 0, 1));
  s.data.node_id = gs::app::NodeIdForm(std::clamp(w.get_node_id_index(), 0, 1));
  s.data.refresh_on_hover = w.get_refresh_index() == 0;
  s.data.show_folded_hands = w.get_folded_hands();
  s.data.line_memory = w.get_line_memory();
  s.data.auto_refresh_values = w.get_auto_refresh_values();
  s.data.explorer.show_eq = w.get_explorer_eq();  // U7
  s.data.explorer.show_ev = w.get_explorer_ev();
  {
    const auto eq = gs::app::parse_edges(std::string(w.get_explorer_eq_edges()));
    const auto ev = gs::app::parse_edges(std::string(w.get_explorer_ev_edges()));
    w.set_explorer_edges_invalid(!eq || !ev);
    if (eq) s.data.explorer.eq_edges = *eq;
    if (ev) s.data.explorer.ev_edges = *ev;
  }
  {  // three increasing pot fractions in (0, 10): the settings file's own check
    const auto sb = gs::app::parse_edges(std::string(w.get_size_bucket_edges()));
    const bool ok = sb && sb->size() == 3 && sb->front() > 0 && sb->back() < 1000;
    w.set_size_buckets_invalid(!ok);
    if (ok) {
      std::vector<double> f;
      for (const double e : *sb) f.push_back(e / 100.0);
      s.data.bucket_edges = std::move(f);
    }
  }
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
  s.files.default_save_mode =
      w.get_save_mode_index() == 1 ? gs::api::SaveMode::kFull : gs::api::SaveMode::kStandard;
  s.files.show_game_chooser = w.get_show_game_chooser();  // UA3
  s.shortcuts.vertical_browsing_ctrl = w.get_vertical_index() == 1;
  s.shortcuts.number_keys_take_actions = w.get_number_keys();
  w.set_solver_error(ss(error));
  if (!(s == settings())) {
    applying_settings_win_ = true;
    set_settings(s);
    applying_settings_win_ = false;
  }
  // Swatches follow the palette preset.
  auto sw = std::make_shared<slint::VectorModel<slint::Color>>();
  const auto pal = settings().action_palette();
  for (int k = 0; k < gs::app::kNumPaletteKeys; ++k) sw->push_back(to_slint(pal.color(gs::app::PaletteKey(k))));
  w.set_swatches(sw);
}

void App::apply_theme_to_windows() {
  const auto& s = settings();
  for (const auto& d : docs_) {
    push_theme_and_data_colors(*d->window(), s);
    d->apply_theme();
  }
  if (settings_win_) push_theme_and_data_colors(**settings_win_, s);
  if (about_) push_theme_and_data_colors(**about_, s);
  if (shortcuts_) push_theme_and_data_colors(**shortcuts_, s);
  if (numbers_) push_theme_and_data_colors(**numbers_, s);
  if (favorites_win_) push_theme_and_data_colors(**favorites_win_, s);
  if (library_) library_->apply_theme(s);
  if (trainer_) trainer_->apply_theme(s);
  if (confirm_) push_theme_and_data_colors(**confirm_, s);
}

void App::set_settings(const gs::app::Settings& s) {
  const fs::path root_before = model_.library_root();
  model_.update_settings(s);  // saved; pushed to every Workspace; on_settings_applied redraws
  apply_theme_to_windows();
  if (settings_win_ && !filling_settings_ && !applying_settings_win_) fill_settings_window();
  event("settings-changed");
  if (model_.library_root() != root_before) {
    reload_templates_and_ranges();
    if (library_) library_->set_root(model_.library_root());
    if (trainer_) trainer_->set_library_root(model_.library_root());
  }
  refresh_dynamic_menus();  // menu states that read settings (number keys, folded hands)
}

}  // namespace isolver
