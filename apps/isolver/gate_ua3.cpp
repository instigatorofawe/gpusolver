// UA3: the gate's "one way to start any solve" checks (iSolver --gate; docs/design/ua3.md, unified_app.md §3.6).
// * File ▸ New (⌘N) shows the game chooser over the frontmost window: preflop / blueprint first, then heads-up
//   postflop, then 3-way postflop (on since UA4; gate_ua4.cpp opens it). A pointer click and Return open each game;
//   both build a valid spot. Escape closes the chooser. New from Template still opens its template.
// * The kind used last is stored with the window state: after a preflop window, the next launch (App::launch, as at
//   start-up with nothing to reopen) opens on the chooser with preflop selected, and Return keeps that preflop
//   window; another game replaces the pristine launch window in place.
// * The gate's own launch (a file on the command line), a file, a restored session, --no-restore and --new-game
//   open no chooser.
// * The preflop setup tab's Postflop section: the sizes and the betting cap edited into the spot, the abstraction
//   preset and its cache state (missing, building, cached). Then that blueprint (20 bb, one size a street, synthetic
//   buckets) solves briefly on the real engine and browses into a flop node.
#include <cstdlib>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>

#include "app.hpp"
#include "app/commands.hpp"
#include "app/file_io.hpp"
#include "app/game_chooser.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/settings.hpp"
#include "app/ui_state.hpp"
#include "document.hpp"
#include "gate_mc7.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "preflop_tab.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;
using gs::app::GameKind;
using nlohmann::json;

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{x - 3, y - 3}));
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

json spot_of(const std::string& text) {
  json j = json::parse(text, nullptr, false);
  if (j.is_object() && j.contains("spot")) return j["spot"];
  return j;
}

struct UA3 {
  GateHooks h;
  Document* host = nullptr;    // the window File ▸ New is chosen from
  Document* hu = nullptr;      // made by the chooser
  Document* pf = nullptr;
  Document* launch = nullptr;  // App::launch's untitled window
  Document* bp = nullptr;      // the Postflop section's blueprint
  std::set<Document*> before;  // the windows open when a step started
  std::vector<Document*> made; // closed at the end of a step group
  gs::app::LaunchPlan plan;
  std::optional<std::string> old_abs_dir;
  bool abs_dir_set = false;
  bool building_seen = false;
  std::function<void(gs::app::WorkspaceEnv&)> old_customize;
  bool ok = true;
  std::string why;

  bool alive(const Document* d) const {
    if (!d) return false;
    for (auto* x : h.app->documents())
      if (x == d && !x->closing() && x->workspace()) return true;
    return false;
  }
  void start() {
    ok = true;
    why.clear();
  }
  void need(bool c, const std::string& what) {
    if (!c) {
      ok = false;
      why += (why.empty() ? "" : "; ") + what;
    }
  }
  std::string verdict(const std::string& detail) { return ok ? detail : "wrong: " + why + " (" + detail + ")"; }
  void mark() {
    before.clear();
    for (auto* d : h.app->documents()) before.insert(d);
  }
  std::vector<Document*> added() const {
    std::vector<Document*> v;
    for (auto* d : h.app->documents())
      if (!before.count(d) && !d->closing()) v.push_back(d);
    return v;
  }
  Document* newest() const {
    const auto v = added();
    return v.empty() ? nullptr : v.back();
  }
  bool any_chooser() const {
    for (auto* d : h.app->documents())
      if (d->game_chooser_open()) return true;
    return false;
  }
  void close(Document*& d) {
    if (alive(d)) d->close_now();
    d = nullptr;
  }
  void close_made() {
    for (auto* d : made)
      if (alive(d)) d->close_now();
    made.clear();
  }
  // Clicks row `i` of the chooser over `d` at its reported rectangle (a frame first); false while not drawn.
  bool click_row(Document* d, int i) {
    if (!alive(d)) return false;
    h.grab(d->window()->window(), 992);
    const auto g = d->game_chooser_geometry(i);
    if (!g) return false;
    click(d->window()->window(), g->x + g->width / 2, g->y + g->height / 2);
    return true;
  }
  void key(Document* d, std::string_view k) {
    if (alive(d)) h.chord(d->window()->window(), gs::app::Shortcut{k});
  }
  void new_chord(Document* d) {
    if (alive(d)) h.chord(d->window()->window(), gs::app::Shortcut{"N", true});
  }
  std::string last() const {
    const auto k = h.app->last_game();
    return k ? std::string(gs::app::game_key(*k)) : "-";
  }
  std::string stored_last() const {  // what the next launch reads (state.json)
    gs::app::UiStateStore s(h.app->model().paths().state_file);
    if (!s.load()) return "-";
    const auto k = gs::app::last_game(s);
    return k ? std::string(gs::app::game_key(*k)) : "-";
  }
  static std::string spot_check(const Document* d) {
    if (!d || !d->workspace()) return "no window";
    const std::string& s = d->workspace()->document().doc().spot_json;
    const gs::api::SpotCheck c = gs::api::check_spot(s);
    if (!c.status.ok()) return c.status.message;
    if (gs::app::is_preflop_spot(s))
      for (const auto& dg : gs::app::preflop_diagnostics(s))
        if (dg.severity >= 2) return dg.message;
    return {};
  }
  void set_abs_dir(const fs::path& dir) {
    if (!abs_dir_set) {
      if (const char* v = std::getenv("GPUSOLVER_ABS_DIR")) old_abs_dir = v;
      abs_dir_set = true;
    }
    ::setenv("GPUSOLVER_ABS_DIR", dir.c_str(), 1);
  }
  void restore_abs_dir() {
    if (!abs_dir_set) return;
    if (old_abs_dir)
      ::setenv("GPUSOLVER_ABS_DIR", old_abs_dir->c_str(), 1);
    else
      ::unsetenv("GPUSOLVER_ABS_DIR");
    abs_dir_set = false;
  }
  const TreeState& ts(Document* d) { return d->window()->global<TreeState>(); }
  const PreflopState& ps(Document* d) { return d->window()->global<PreflopState>(); }
  std::string field(Document* d, int i) {
    const auto f = ts(d).get_fields();
    return f && size_t(i) < f->row_count() ? std::string(f->row_data(size_t(i))->text) : std::string("?");
  }
  void edit(Document* d, int i, const std::string& text) {
    ts(d).invoke_field_edited(i, slint::SharedString(text));
    ts(d).invoke_field_done(i);
  }
};

}  // namespace

void add_ua3_steps(const GateHooks& hooks) {
  auto u = std::make_shared<UA3>();
  u->h = hooks;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };

  // ---- File ▸ New: the command, New from Template, then the chooser from ⌘N.
  add("ua3-file-menu", [u] {
    u->start();
    const gs::app::Command* c = gs::app::find_command("file.new");
    u->need(c && c->title == "New..." && c->shortcut.key == "N" && c->shortcut.primary, "File ▸ New... ⌘N");
    u->mark();
    Document* t = u->h.app->new_from_template(0);
    u->need(t && u->alive(t) && !t->workspace()->preflop() && UA3::spot_check(t).empty(),
            "New from Template opens its heads-up template");
    u->need(!u->any_chooser(), "New from Template shows no chooser");
    u->close(t);
    // Preflop as the kind used last: the chooser preselects it, a click then selects heads-up postflop.
    gs::app::set_last_game(u->h.app->model().ui_state(), GameKind::kPreflop);
    u->host = u->alive(u->h.doc) ? u->h.doc : u->h.app->frontmost();
    u->need(u->alive(u->host), "a window to choose from");
    u->h.record("ua3-file-menu", u->ok, u->verdict(c ? std::string(c->title) : "-"));
    if (u->alive(u->host)) {
      u->host->window()->show();
      u->h.app->note_activated(*u->host);
      u->h.clear_events();
      u->mark();
      u->new_chord(u->host);
    }
    return true;
  });
  add("ua3-chooser", [u] {
    if (!u->alive(u->host)) return true;
    if (!u->host->game_chooser_open()) {
      if (u->h.waited() == 10) {
        u->h.info("ua3-chooser", "⌘N did not reach the window: File ▸ New... through its command");
        u->host->command("file.new");
      }
      if (u->h.waited() < 40) return false;
    }
    if (u->host->game_chooser_open() && !u->host->game_chooser_geometry(1) && u->h.waited() < 40) {
      u->h.grab(u->host->window()->window(), 992);
      return false;
    }
    u->start();
    const gs::app::GameChooser* c = u->host->game_chooser();
    u->need(c != nullptr, "the chooser is open");
    u->need(u->added().empty(), "no new window yet");
    if (c) {
      u->need(c->rows().size() == 5 && c->rows()[0].kind == GameKind::kPreflop &&
                  c->rows()[1].kind == GameKind::kHeadsUpPostflop && c->rows()[2].kind == GameKind::kThreeWayPostflop &&
                  c->rows()[3].kind == GameKind::kPloHeadsUpPostflop && c->rows()[4].kind == GameKind::kPloPreflop,
              "NLHE preflop / HU / 3-way, then PLO HU / preflop");
      const GameKind pre = u->h.app->last_game().value_or(gs::app::kDefaultGame);
      u->need(c->selected_kind() == pre, "the kind used last preselected (" + u->last() + ")");
      u->need(!u->host->launch_window(), "not a launch window (File ▸ New opens a new one)");
    }
    const auto rows = u->host->window()->global<GameChooserState>().get_rows();
    u->need(rows && rows->row_count() == 5 && std::string(rows->row_data(0)->title) == "NLHE preflop / blueprint",
            "the sheet's rows");
    u->h.record("ua3-chooser", u->ok, u->verdict("⌘N: the chooser, " + u->last() + " selected"));
    u->h.shot(u->host->window()->window(), "ua3_chooser.png");
    if (!u->click_row(u->host, 1)) u->h.info("ua3-chooser", "row 1 not drawn");
    return true;
  }, 80);
  // A pointer click selects heads-up postflop, Return opens it: a new heads-up window with a valid spot.
  add("ua3-new-hu", [u] {
    if (!u->alive(u->host)) return true;
    if (u->h.waited() == 1) {
      const auto* c = u->host->game_chooser();
      if (!c || c->selected_kind() != GameKind::kHeadsUpPostflop || !u->h.saw("game-chooser:select:hu_postflop")) {
        u->h.record("ua3-new-hu-click", false, "the click did not select heads-up postflop");
        if (c) u->host->window()->global<GameChooserState>().invoke_row_clicked(1);
      }
      u->key(u->host, "Return");
      return false;
    }
    if (!u->h.saw_prefix("game-chosen:") && u->h.waited() < 40) return false;
    u->hu = u->newest();
    u->start();
    u->need(u->h.saw("game-chooser:open:preflop"), "preflop / blueprint preselected (used last)");
    u->need(u->h.saw("game-chooser:select:hu_postflop"), "the click selected heads-up postflop");
    u->need(u->h.saw("game-chosen:hu_postflop:new"), "Return opened heads-up postflop in a new window");
    u->need(u->alive(u->hu) && !u->hu->workspace()->preflop() && u->hu->game_kind() == GameKind::kHeadsUpPostflop,
            "a heads-up postflop window");
    const std::string chk = UA3::spot_check(u->hu);
    u->need(chk.empty(), "a valid spot (" + chk + ")");
    u->need(u->alive(u->host) && !u->host->game_chooser_open(), "the chooser closed, its window kept");
    u->need(u->last() == "hu_postflop", "the kind used last: hu_postflop (" + u->last() + ")");
    u->h.record("ua3-new-hu", u->ok,
                u->verdict(u->alive(u->hu) ? u->hu->workspace()->window_title() + ", " +
                                                 std::to_string(gs::app::spot_seat_count(
                                                     u->hu->workspace()->document().doc().spot_json)) +
                                                 " seats"
                                           : "-"));
    if (u->alive(u->hu)) {
      u->made.push_back(u->hu);
      u->h.clear_events();
      u->mark();
      u->new_chord(u->hu);
    }
    return true;
  }, 60);
  // From that window: ↑ to preflop / blueprint, Return: a new preflop window with a valid spot.
  add("ua3-new-preflop", [u] {
    if (!u->alive(u->hu)) return true;
    if (!u->hu->game_chooser_open()) {
      if (u->h.waited() == 10) u->hu->command("file.new");
      if (u->h.waited() < 40) return false;
    }
    if (u->h.waited() < 2) return false;
    const gs::app::GameChooser* c = u->hu->game_chooser();
    if (!u->h.saw_prefix("game-chosen:") && c) {
      if (c->selected_kind() != GameKind::kPreflop) {
        u->key(u->hu, "UpArrow");
        return false;
      }
      u->key(u->hu, "Return");
      return false;
    }
    if (!u->h.saw_prefix("game-chosen:") && u->h.waited() < 40) return false;
    u->pf = u->newest();
    u->start();
    u->need(u->h.saw("game-chooser:open:hu_postflop"), "heads-up postflop preselected (used last)");
    u->need(u->h.saw("game-chooser:select:preflop"), "↑ selected preflop / blueprint");
    u->need(u->h.saw("game-chosen:preflop:new"), "Return opened preflop / blueprint");
    u->need(u->alive(u->pf) && u->pf->workspace()->preflop() && u->pf->preflop_tab(), "a preflop window, its setup tab");
    const std::string chk = UA3::spot_check(u->pf);
    u->need(chk.empty(), "a valid preflop spot (" + chk + ")");
    u->need(u->last() == "preflop" && u->stored_last() == "preflop",
            "preflop used last, in state.json (" + u->stored_last() + ")");
    u->h.record("ua3-new-preflop", u->ok,
                u->verdict(u->alive(u->pf) ? u->pf->workspace()->window_title() : std::string("-")));
    if (u->alive(u->pf)) {
      u->made.push_back(u->pf);
      u->h.shot(u->pf->window()->window(), "ua3_new_preflop.png");
      u->h.clear_events();
      u->mark();
      u->new_chord(u->pf);
    }
    return true;
  }, 80);
  // Escape: the chooser closes, nothing opens.
  add("ua3-escape", [u] {
    if (!u->alive(u->pf)) return true;
    if (!u->pf->game_chooser_open() && u->h.waited() < 10) return false;
    if (u->h.waited() < 12) {
      if (u->h.waited() == 10 && !u->pf->game_chooser_open()) u->pf->command("file.new");
      if (u->h.waited() == 11) u->key(u->pf, "Escape");
      return false;
    }
    u->start();
    u->need(u->h.saw("game-chooser:cancel") && !u->pf->game_chooser_open(), "Escape closed the chooser");
    u->need(u->added().empty(), "no window opened");
    u->h.record("ua3-escape", u->ok, u->verdict("Escape"));
    u->close_made();
    return true;
  }, 40);

  // ---- The launch: after a preflop window, the next launch opens on the chooser with preflop selected.
  add("ua3-relaunch", [u] {
    if (u->h.waited() == 0) {
      u->h.clear_events();
      u->mark();
      LaunchRequest r;  // nothing to reopen (no files, links or session)
      u->plan = u->h.app->launch(r);
      return false;
    }
    u->launch = u->newest();
    if (u->alive(u->launch) && !u->launch->game_chooser_geometry(0) && u->h.waited() < 30) {
      u->h.grab(u->launch->window()->window(), 992);
      return false;
    }
    u->start();
    u->need(u->stored_last() == "preflop", "state.json: preflop used last (" + u->stored_last() + ")");
    u->need(u->plan.untitled && u->plan.chooser && u->plan.kind == GameKind::kPreflop, "the plan: chooser, preflop");
    u->need(u->alive(u->launch) && u->launch->workspace()->preflop(), "an untitled preflop window");
    u->need(u->alive(u->launch) && u->launch->game_chooser_open() && u->launch->launch_window() &&
                u->launch->game_chooser()->selected_kind() == GameKind::kPreflop,
            "on the chooser, preflop selected");
    u->need(u->h.saw("launch-window:preflop:chooser"), "the launch event");
    u->h.record("ua3-relaunch", u->ok, u->verdict("launch: preflop selected"));
    if (u->alive(u->launch)) {
      u->h.shot(u->launch->window()->window(), "ua3_launch_chooser.png");
      u->key(u->launch, "Return");
    }
    return true;
  }, 40);
  add("ua3-relaunch-return", [u] {
    if (!u->alive(u->launch)) {
      u->h.record("ua3-relaunch-return", false, "the launch window went away");
      return true;
    }
    if (!u->h.saw_prefix("game-chosen:") && u->h.waited() < 20) return false;
    u->start();
    u->need(u->h.saw("game-chosen:preflop:kept"), "Return kept the launch window");
    u->need(u->launch->workspace()->preflop() && !u->launch->game_chooser_open(), "a preflop window, the chooser gone");
    u->need(u->added().size() == 1, "one window from the launch");
    u->h.record("ua3-relaunch-return", u->ok, u->verdict(u->launch->workspace()->window_title()));
    u->close(u->launch);
    u->h.clear_events();
    u->mark();
    LaunchRequest r;
    u->plan = u->h.app->launch(r);  // again: preflop selected; ↓ and Return replace it with heads-up postflop
    u->launch = u->newest();
    return true;
  });
  add("ua3-relaunch-replace", [u] {
    if (u->h.waited() < 2) return false;
    if (u->h.waited() == 2) {
      if (u->alive(u->launch)) {
        u->key(u->launch, "DownArrow");
        u->key(u->launch, "Return");
      }
      return false;
    }
    if (!u->h.saw_prefix("game-chosen:") && u->h.waited() < 20) return false;
    u->start();
    Document* rep = u->newest();
    u->need(u->h.saw("game-chosen:hu_postflop:replaced"), "↓ Return: heads-up postflop replaced the launch window");
    u->need(!u->alive(u->launch), "the preflop launch window closed");
    u->need(u->alive(rep) && rep != u->launch && !rep->workspace()->preflop() && u->added().size() == 1,
            "one heads-up window in its place");
    const std::string chk = UA3::spot_check(rep);
    u->need(chk.empty(), "a valid spot (" + chk + ")");
    u->need(u->last() == "hu_postflop", "heads-up postflop used last");
    u->h.record("ua3-relaunch-replace", u->ok, u->verdict(u->alive(rep) ? rep->workspace()->window_title() : "-"));
    u->launch = nullptr;
    u->close(rep);
    return true;
  }, 40);
  // Files, a restored session, --no-restore and --new-game: no chooser.
  add("ua3-launch-skips", [u] {
    u->start();
    const gs::app::LaunchPlan& own = u->h.app->last_launch();
    u->need(!own.untitled && !own.chooser, "the gate's launch (a file) opened no untitled window");
    const fs::path src = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "S3_QsJh2h.ispot";
    const auto text = gs::app::read_file(src);
    const fs::path a = u->h.docs / "ua3_launch_file.ispot", b = u->h.docs / "ua3_restored.ispot";
    u->need(text && gs::app::write_file_atomic(a, *text) && gs::app::write_file_atomic(b, *text), "test files");
    std::string detail;
    {  // a file (command line, double-click)
      gs::app::set_last_game(u->h.app->model().ui_state(), GameKind::kPreflop);
      u->mark();
      LaunchRequest r;
      r.files = {a};
      const auto p = u->h.app->launch(r);
      const auto v = u->added();
      u->need(!p.untitled && v.size() == 1 && !u->any_chooser(), "a file: its window, no chooser");
      u->need(u->last() == "hu_postflop", "a file opened is the kind used last");
      for (auto* d : v) u->made.push_back(d);
      detail += "file " + std::to_string(v.size());
    }
    {  // a restored session: not a choice
      gs::app::set_last_game(u->h.app->model().ui_state(), GameKind::kPreflop);
      u->mark();
      LaunchRequest r;
      r.restore = {b};
      const auto p = u->h.app->launch(r);
      const auto v = u->added();
      u->need(!p.untitled && v.size() == 1 && !u->any_chooser(), "a restored session: its window, no chooser");
      u->need(u->last() == "preflop", "a restore leaves the kind used last");
      for (auto* d : v) u->made.push_back(d);
      detail += ", restore " + std::to_string(v.size());
    }
    {  // --no-restore: heads-up postflop, whatever was used last
      u->mark();
      LaunchRequest r;
      r.restore_state = false;
      const auto p = u->h.app->launch(r);
      Document* d = u->newest();
      u->need(p.untitled && !p.chooser && u->alive(d) && !d->workspace()->preflop() && !u->any_chooser(),
              "--no-restore: heads-up postflop, no chooser");
      if (d) u->made.push_back(d);
    }
    {  // --new-game preflop
      u->mark();
      LaunchRequest r;
      r.restore_state = false;
      r.game = GameKind::kPreflop;
      const auto p = u->h.app->launch(r);
      Document* d = u->newest();
      u->need(p.untitled && !p.chooser && u->alive(d) && d->workspace()->preflop() && !u->any_chooser(),
              "--new-game preflop: a preflop window, no chooser");
      if (d) u->made.push_back(d);
    }
    u->h.record("ua3-launch-skips", u->ok, u->verdict(detail + ", --no-restore, --new-game"));
    u->close_made();
    return true;
  });

  // ---- Crash recovery at launch: the untitled window waits for the answer. Restore: the recovered document is the
  // launch's window (no chooser). Cancel: the launch window with the chooser, as with nothing to recover.
  add("ua3-launch-recovery", [u] {
    const fs::path dir = u->h.app->model().paths().recovery_dir;
    const fs::path copy = dir / "ua3_gate_recovery.ispot", note = dir / "ua3_gate_recovery.json";
    auto write_copy = [&] {
      const auto text = gs::app::read_file(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "S3_QsJh2h.ispot");
      fs::create_directories(dir);
      return text && gs::app::write_file_atomic(copy, *text) &&
             gs::app::write_file_atomic(note, json{{"file", ""}, {"saved_at", 1}}.dump());
    };
    // The folder also holds the autosave copies of the gate's open, edited documents: they are set aside while the
    // step runs, so the question offers this step's copy alone, and put back at the end.
    const fs::path aside = u->h.docs / "ua3_recovery_aside";
    auto set_aside = [&] {
      std::error_code ec;
      fs::create_directories(aside, ec);
      for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().stem() != "ua3_gate_recovery") fs::rename(it->path(), aside / it->path().filename(), ec);
    };
    auto put_back = [&] {
      std::error_code ec;
      for (fs::directory_iterator it(aside, ec), end; !ec && it != end; it.increment(ec))
        fs::rename(it->path(), dir / it->path().filename(), ec);
    };
    auto cleanup = [&] {
      std::error_code ec;
      fs::remove(copy, ec);
      fs::remove(note, ec);
    };
    const int w = u->h.waited();
    if (w == 0) {
      u->start();
      u->need(!u->h.app->confirm_open(), "no question open before");
      set_aside();
      u->need(write_copy(), "a recovery copy");
      u->need(u->h.app->model().recoveries().size() == 1, "one copy to offer");
      gs::app::set_last_game(u->h.app->model().ui_state(), GameKind::kPreflop);
      u->h.clear_events();
      u->mark();
      LaunchRequest r;  // nothing to reopen, the recovery offer as at start-up
      r.offer_recovery = true;
      u->plan = u->h.app->launch(r);
      u->need(u->plan.untitled && u->plan.after_recovery && u->plan.chooser, "the plan waits for the answer");
      u->need(u->added().empty() && u->h.app->confirm_open(), "the question, no window yet");
      return false;
    }
    if (w == 2) {
      u->h.app->answer_confirm(DialogChoice::kAccept);  // Restore
      return false;
    }
    if (w == 4) {
      const auto v = u->added();
      u->need(v.size() == 1 && !u->any_chooser(), "Restore: the recovered document, no chooser (" +
                                                       std::to_string(v.size()) + " windows)");
      u->need(u->h.saw("launch-window:recovered") && !u->h.saw_prefix("launch-window:preflop"),
              "no launch window after a restore");
      for (auto* d : v) u->made.push_back(d);
      u->close_made();
      cleanup();
      u->need(write_copy(), "a second recovery copy");
      u->h.clear_events();
      u->mark();
      LaunchRequest r;
      r.offer_recovery = true;
      u->plan = u->h.app->launch(r);
      u->need(u->added().empty() && u->h.app->confirm_open(), "asked again, no window yet");
      return false;
    }
    if (w == 6) {
      u->h.app->answer_confirm(DialogChoice::kCancel);  // keeps the copy for the next launch
      return false;
    }
    if (w < 8) return false;
    Document* d = u->newest();
    u->need(u->added().size() == 1 && u->alive(d) && d->game_chooser_open() && d->launch_window() &&
                d->workspace()->preflop(),
            "Cancel: the preflop launch window on the chooser");
    u->need(u->h.saw("launch-window:preflop:chooser"), "the launch event after the answer");
    u->h.record("ua3-launch-recovery", u->ok, u->verdict("restore: the recovered window; cancel: the chooser"));
    if (d) u->made.push_back(d);
    u->close_made();
    cleanup();
    put_back();
    return true;
  }, 40);
  // Settings ▸ Files: the chooser switch and the game used last.
  add("ua3-settings-files", [u] {
    if (u->h.waited() == 0) {
      u->h.app->show_settings(3);
      return false;
    }
    auto* sw = u->h.app->settings_window();
    if (!sw && u->h.waited() < 20) return false;
    u->start();
    u->need(sw != nullptr, "the Settings window");
    std::string detail;
    if (sw) {
      auto& w = **sw;
      const auto names = w.get_game_names();
      u->need(w.get_show_game_chooser() && u->h.app->settings().files.show_game_chooser, "the chooser on by default");
      // Every game File ▸ New offers (PL7 added the PLO games), preflop first.
      u->need(names && names->row_count() == gs::app::available_games().size() &&
                  std::string(*names->row_data(0)) == "NLHE preflop / blueprint",
              "the games");
      gs::app::set_last_game(u->h.app->model().ui_state(), GameKind::kHeadsUpPostflop);
      w.invoke_last_game_picked(0);  // preflop / blueprint
      u->need(u->last() == "preflop" && u->stored_last() == "preflop", "picked: preflop, in state.json");
      w.set_show_game_chooser(false);
      w.invoke_apply();
      const auto saved = gs::app::load_settings(u->h.app->model().paths().settings_file);
      u->need(!u->h.app->settings().files.show_game_chooser && !saved.files.show_game_chooser, "the switch saved off");
      u->mark();
      LaunchRequest r;
      const auto p = u->h.app->launch(r);
      Document* d = u->newest();
      u->need(p.untitled && !p.chooser && p.kind == GameKind::kPreflop && u->alive(d) && d->workspace()->preflop() &&
                  !u->any_chooser(),
              "off: the preflop window, no chooser");
      if (d) u->made.push_back(d);
      w.set_show_game_chooser(true);
      w.invoke_apply();
      u->need(u->h.app->settings().files.show_game_chooser, "back on");
      w.hide();
      detail = "switch and game used last";
    }
    u->h.record("ua3-settings-files", u->ok, u->verdict(detail));
    u->close_made();
    return true;
  }, 40);

  // ---- The Postflop section, then a brief real blueprint solve browsed into a flop.
  add("ua3-postflop-open", [u] {
    // The real preflop engine for this window (the gate runs preflop documents on the synthetic stub otherwise).
    u->old_customize = u->h.app->model().customize_env;
    auto old = u->old_customize;
    u->h.app->model().customize_env = [old](gs::app::WorkspaceEnv& e) {
      if (old) old(e);
      e.preflop_engine_id = "nlhe_mccfr";
    };
    u->bp = u->h.app->new_preflop("hu_100bb_blueprint");
    u->h.app->model().customize_env = u->old_customize;
    u->h.record("ua3-postflop-open", u->alive(u->bp) && u->bp->workspace()->preflop(),
                u->alive(u->bp) ? u->bp->workspace()->window_title() + " on " + u->bp->workspace()->job().engine_id()
                                : "no window");
    if (u->alive(u->bp)) u->bp->window()->window().set_size(slint::LogicalSize({1280.0f, 900.0f}));
    return true;
  });
  add("ua3-postflop-section", [u] {
    Document* d = u->bp;
    if (!u->alive(d) || !d->preflop_tab()) return true;
    if (u->h.waited() < 3) return false;
    using F = gs::app::PreflopTabModel;
    auto& m = d->preflop_tab()->model();
    u->start();
    const auto menu = m.postflop_menu();
    u->need(u->ps(d).get_postflop() && u->ps(d).get_postflop_editable() && menu && menu->editable,
            "postflop on, its sizes editable");
    if (menu)
      u->need(u->field(d, F::kPostflopFlopBet) == menu->bet[0] && u->field(d, F::kPostflopTurnRaise) == menu->raise[1] &&
                  u->field(d, F::kPostflopRaiseCap) == gs::app::betting_cap_text(menu->raise_cap),
              "the fields show the menu (flop bets '" + u->field(d, F::kPostflopFlopBet) + "')");
    // A small tree for the solve: 20 bb, one size a street, a betting cap of 2 (a bet, then an all-in raise).
    u->edit(d, F::kStack, "20");
    u->edit(d, F::kPostflopFlopBet, "50");
    u->edit(d, F::kPostflopTurnBet, "75");
    u->edit(d, F::kPostflopRiverBet, "75");
    u->edit(d, F::kPostflopRaiseCap, "2");
    const json s = spot_of(d->workspace()->document().doc().spot_json);
    bool sizes = s.contains("tree") && s["tree"].contains("postflop") && !s["tree"]["postflop"].empty();
    if (sizes)
      for (const json& rule : s["tree"]["postflop"]) {
        const json& t = rule["tree"];
        for (const json& e : t["sizes"]["flop"]) sizes = sizes && e.value("bet", "") == "50";
        for (const json& e : t["sizes"]["river"]) sizes = sizes && e.value("bet", "") == "75";
        sizes = sizes && t.value("raise_cap", json()) == json::array({1, 1, 1});
      }
    u->need(sizes, "the spot: flop 50, river 75, raise_cap 1 (betting cap 2) in every rule and role");
    u->need(u->field(d, F::kPostflopRaiseCap) == "2" && !std::string(u->ts(d).get_blocked_text()).size(),
            "the fields took the edits");
    u->need(d->workspace()->document().undo_stack().undo_title() == "Undo Edit Postflop Betting cap", "an undo step");
    // The abstraction preset and its state in the cache (a gate directory).
    const fs::path cache = u->h.docs / "ua3_abs";
    fs::create_directories(cache);
    u->set_abs_dir(cache);
    const auto items = u->ps(d).get_abstraction_items();
    // UA7: the presets, then Custom... (the card-abstraction sheet).
    u->need(items && items->row_count() == gs::api::abstraction_presets().size() + 1 &&
                std::string(*items->row_data(0)).starts_with("Bring-up") &&
                std::string(*items->row_data(items->row_count() - 1)) == "Custom...",
            "the abstraction presets");
    u->ts(d).invoke_choice_set("pf.abstraction", 0);
    const json o = json::parse(d->workspace()->document().doc().engine->options_json, nullptr, false);
    u->need(o.is_object() && o["abstraction"].value("fingerprint", "") == gs::api::abstraction_presets()[0].fingerprint,
            "Bring-up in the engine options");
    u->need(std::string(u->ps(d).get_abstraction_state()) == "Missing", "Missing (" + std::string(u->ps(d).get_abstraction_state()) + ")");
    std::ofstream(cache / "bringup.gsabs-building") << "gsabs build --preset bringup\n";
    u->h.record("ua3-postflop-section", u->ok, u->verdict("sizes, betting cap, abstraction: " +
                                                         std::string(u->ps(d).get_abstraction_detail())));
    return true;
  });
  add("ua3-abstraction-state", [u] {
    Document* d = u->bp;
    if (!u->alive(d)) return true;
    const fs::path cache = u->h.docs / "ua3_abs";
    const fs::path file = cache / (gs::api::abstraction_presets()[0].fingerprint.substr(7) + ".gsabs");
    const std::string st(u->ps(d).get_abstraction_state());
    if (!fs::exists(file)) {  // the window notices a build on its own (a few seconds)
      if (st != "Building" && u->h.waited() < 80) return false;
      u->building_seen = st == "Building";
      u->h.info("ua3-abstraction-state", st + ": " + std::string(u->ps(d).get_abstraction_detail()));
      u->h.shot(d->window()->window(), "ua3_postflop_section.png");
      std::error_code ec;
      fs::remove(cache / "bringup.gsabs-building", ec);
      std::ofstream(file) << "x";
      return false;
    }
    if (st != "Cached" && u->h.waited() < 160) return false;
    u->h.record("ua3-abstraction-state", u->building_seen && st == "Cached",
                std::string(u->building_seen ? "" : "wrong: no Building state; ") + "Missing -> Building -> " + st +
                    " (" + std::string(u->ps(d).get_abstraction_detail()) + ")");
    u->restore_abs_dir();
    // The solve: synthetic buckets and the test equity tables (nothing to build), two iterations.
    const std::string tables = (fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity").string();
    d->workspace()->document().update("Gate Options", [&](gs::app::SpotDocument& doc) {
      json oo = json::parse(doc.engine->options_json, nullptr, false);
      if (!oo.is_object()) oo = json::object();
      oo["tables_dir"] = tables;
      oo["traversals_per_iteration"] = 2048;
      oo["abstraction"] = {{"fingerprint", "synthetic:mod:8,8,8"}};
      oo["buckets"] = {{"flop", 8}, {"turn", 8}, {"river", 8}};
      doc.engine->options_json = oo.dump();
    });
    d->preflop_tab()->refresh();
    u->edit(d, gs::app::PreflopTabModel::kMaxIterations, "2");
    u->h.clear_events();
    d->command("tree.build");
    return true;
  }, 200);
  add("ua3-blueprint-solve", [u] {
    Document* d = u->bp;
    if (!u->alive(d)) return true;
    auto& w = *d->workspace();
    const auto st = w.job().state();
    if (st == gs::api::JobState::kFailed) {
      u->h.record("ua3-blueprint-solve", false, "failed: " + w.job().progress().error.message);
      return true;
    }
    if (st == gs::api::JobState::kReady && !u->h.saw("command:solver.go")) {
      d->command("solver.go");
      return false;
    }
    if (st != gs::api::JobState::kFinished && st != gs::api::JobState::kStopped) return false;
    u->start();
    u->need(w.job().engine_id() == "nlhe_mccfr", "the real engine (" + w.job().engine_id() + ")");
    u->need(std::string(u->ps(d).get_abstraction_state()) == "Synthetic", "the synthetic abstraction shown");
    u->h.record("ua3-blueprint-solve", u->ok,
                u->verdict("it " + std::to_string(w.job().progress().iteration) + ", " + w.job().stats().primary_label +
                           " " + w.job().stats().primary));
    d->command("view.tab.browser");
    d->browser().go_to("C/X/DQsJh2h");
    return true;
  }, 2400);
  add("ua3-blueprint-flop", [u] {
    Document* d = u->bp;
    if (!u->alive(d)) return true;
    const auto* s = d->browser().snapshot();
    const bool at = !d->browser().loading() && s && s->node().header.path == "C/X/DQsJh2h";
    if ((!at || u->h.waited() < 3) && u->h.waited() < 300) {
      if (u->h.waited() == 100 && !at) d->browser().go_to("C/X/DQsJh2h");
      return false;
    }
    u->start();
    u->need(at, "at C/X/DQsJh2h (" + (s ? s->node().header.path : std::string("-")) + ")");
    if (at) {
      u->need(s->node().header.street == gs::api::Street::kFlop && s->node().header.board.size() == 3, "a flop node");
      u->need(!s->node().strategy.empty() && !s->node().header.actions.empty(), "a postflop strategy");
    }
    u->h.record("ua3-blueprint-flop", u->ok,
                u->verdict(at ? std::to_string(s->node().header.actions.size()) + " actions, actor " +
                                    std::to_string(s->node().header.actor)
                              : "-"));
    u->h.shot(d->window()->window(), "ua3_blueprint_flop.png");
    u->close(u->bp);
    return true;
  }, 320);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(1900, "ua3", add_ua3_steps);

}  // namespace isolver
