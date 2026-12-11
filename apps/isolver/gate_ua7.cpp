// UA7: the gate's card-abstraction library and in-app builds (iSolver --gate; docs/design/ua7.md §4, §5 E7,
// unified_app.md §3.10). Builds use test tables (AbstractionBuildSpec::test_tables: a valid gs.abs/1 file of a few KB,
// every phase walked in about 2 s, cancel honoured) in a cache under the gate directory; the rest is the real path.
// * A preflop window with postflop on: the Abstraction choice ends with Custom...; the default is Missing with Build,
//   Find… and Manage…. Custom... opens the sheet on New abstraction.
// * New abstraction: 100 / 100 / 300 buckets and a name typed; the estimates (time, memory, file, this spot's
//   blueprint store); Build (a click). The strip shows the phase and a percentage that never goes back; the Postflop
//   section shows Building. When it ends: the library lists it, the document names its fingerprint (one undo step),
//   the picker shows it, and Solve when built builds the tree (the stub engine).
// * Cancel (a click) of a second build: Cancelled, no file, no marker.
// * Library: the entry (Test tables), rename (the picker follows), Delete File asks then deletes (the entry stays Not
//   built), Build from the library makes the same file again, Use on Bring-up writes it (Undo Change Card
//   Abstraction).
// * Import… of a .gsabs file (the scripted dialog) puts it back in the cache.
// * The Postflop section's Build and Cancel build; Solve ▸ Card Abstractions… opens the library; Quit while a build
//   runs asks first (Keep Building keeps it).
// * A choice made while a "Use when built" build runs wins (no switch, no solve). A window that starts a build and
//   closes beside others closes without a question; the build goes on and the library records it.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "abstraction_controller.hpp"
#include "app.hpp"
#include "app/abstraction_library.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "document.hpp"
#include "gate_mc7.hpp"
#include "gpusolver/api/abstractions.hpp"
#include "preflop_tab.hpp"
#include "shell_catalog.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;
using gs::app::AbstractionEntryState;
using gs::app::GameKind;
using M = gs::app::AbstractionSheetModel;
using nlohmann::json;

constexpr const char* kName = "Gate wide river";
constexpr const char* kRenamed = "Gate river";

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{x - 3, y - 3}));
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

struct UA7 {
  GateHooks h;
  Document* pf = nullptr;
  bool ok = true;
  std::string why;
  int phase = 0;
  double last_fraction = 0;
  int32_t last_phase = -1;
  bool monotone = true, ordered = true, building_seen = false;
  Document* pf2 = nullptr;  // ua7-window-close: the window that starts a build, then closes
  uint64_t build_id = 0;
  std::string phases;
  std::string fp;  // the gate build's fingerprint
  fs::path cache;
  std::optional<std::string> old_abs_dir;
  bool abs_dir_set = false;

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
  const AbstractionSheetState& as(Document* d) { return d->window()->global<AbstractionSheetState>(); }
  const PreflopState& ps(Document* d) { return d->window()->global<PreflopState>(); }
  gs::app::AppModel& model() { return h.app->model(); }
  bool click_at(Document* d, int id) {
    if (!alive(d) || !d->abstractions()) return false;
    h.grab(d->window()->window(), 991);
    const auto g = d->abstractions()->geometry(id);
    if (!g) return false;
    click(d->window()->window(), g->x + g->width / 2, g->y + g->height / 2);
    return true;
  }
  void press(Document* d, int id, const std::string& step, const std::function<void()>& fallback) {
    if (!click_at(d, id)) {
      h.info(step, "control " + std::to_string(id) + " not drawn: its callback instead");
      fallback();
    }
  }
  static std::vector<std::string> items(const std::shared_ptr<slint::Model<slint::SharedString>>& m) {
    std::vector<std::string> v;
    if (m)
      for (size_t i = 0; i < m->row_count(); ++i) v.push_back(std::string(*m->row_data(i)));
    return v;
  }
  static int preset(const std::string& id) {
    const auto p = gs::api::abstraction_presets();
    for (size_t i = 0; i < p.size(); ++i)
      if (p[i].id == id) return int(i);
    return -1;
  }
  static int index_of(const std::vector<std::string>& v, const std::string& s) {
    for (size_t i = 0; i < v.size(); ++i)
      if (v[i] == s || v[i].starts_with(s + ":")) return int(i);
    return -1;
  }
  std::string doc_fp(Document* d) {
    const auto& doc = d->workspace()->document().doc();
    return gs::app::blueprint_abstraction(doc.engine ? doc.engine->options_json : std::string()).fingerprint;
  }
  int row_of(Document* d, const std::string& title) {
    const auto rows = as(d).get_rows();
    for (size_t i = 0; rows && i < rows->row_count(); ++i)
      if (std::string(rows->row_data(i)->title) == title) return int(i);
    return -1;
  }
  bool no_leftovers() const {
    std::error_code ec;
    for (fs::directory_iterator it(cache, ec), end; !ec && it != end; it.increment(ec)) {
      const std::string n = it->path().filename().string();
      if (n.find(".tmp") != std::string::npos || n.ends_with(".gsabs-building")) return false;
    }
    return true;
  }
  size_t gsabs_files() const {
    size_t n = 0;
    std::error_code ec;
    for (fs::directory_iterator it(cache, ec), end; !ec && it != end; it.increment(ec))
      n += it->path().extension() == ".gsabs";
    return n;
  }
  void set_abs_dir() {
    if (const char* v = std::getenv("GPUSOLVER_ABS_DIR")) old_abs_dir = v;
    abs_dir_set = true;
    ::setenv("GPUSOLVER_ABS_DIR", cache.c_str(), 1);
  }
  void restore() {
    model().abstraction_builds().set_test_tables(false);
    if (!abs_dir_set) return;
    if (old_abs_dir)
      ::setenv("GPUSOLVER_ABS_DIR", old_abs_dir->c_str(), 1);
    else
      ::unsetenv("GPUSOLVER_ABS_DIR");
    abs_dir_set = false;
  }
};

}  // namespace

void add_ua7_steps(const GateHooks& hooks) {
  auto u = std::make_shared<UA7>();
  u->h = hooks;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };

  // ---- The picker and the Postflop section; Custom... opens the sheet.
  add("ua7-picker", [u] {
    if (u->h.waited() == 0) {
      u->cache = u->h.docs / "ua7_abs";
      std::error_code ec;
      fs::remove_all(u->cache, ec);
      fs::create_directories(u->cache);
      u->set_abs_dir();
      u->model().abstraction_builds().set_test_tables(true);
      u->model().abstraction_library().refresh();
      u->pf = u->h.app->new_game(GameKind::kPreflop, false);
      return false;
    }
    Document* d = u->pf;
    if (u->h.waited() == 3 && u->alive(d)) {
      d->window()->global<TreeState>().invoke_flag_toggled("pf.postflop", true);
      d->window()->window().set_size(slint::LogicalSize({1280.0f, 900.0f}));
    }
    if (u->h.waited() < 8) return false;
    u->start();
    u->need(u->alive(d) && d->preflop_tab() && d->abstractions(), "a preflop window");
    if (!u->alive(d) || !d->preflop_tab()) {
      u->h.record("ua7-picker", false, "no preflop window");
      return true;
    }
    const auto it = UA7::items(u->ps(d).get_abstraction_items());
    const size_t np = gs::api::abstraction_presets().size();
    u->need(it.size() == np + 1 && it.back() == "Custom..." && it[0].starts_with("Bring-up"),
            "the presets, then Custom... (" + std::to_string(it.size()) + " items)");
    u->need(std::string(u->ps(d).get_abstraction_state()) == "Missing" && u->ps(d).get_abstraction_can_build() &&
                u->ps(d).get_abstraction_can_find() && !u->ps(d).get_abstraction_can_cancel(),
            "Default Missing: Build and Find… offered (" + std::string(u->ps(d).get_abstraction_state()) + ")");
    u->need(std::string(u->ps(d).get_abstraction_detail()).starts_with("Build it here (about "),
            "the estimate in the detail (" + std::string(u->ps(d).get_abstraction_detail()) + ")");
    u->h.shot(d->window()->window(), "ua7_postflop_missing.png");
    u->h.clear_events();
    d->window()->global<TreeState>().invoke_choice_set("pf.abstraction", int(it.size()) - 1);
    u->need(u->h.saw("abstractions:open:new") && d->abstractions()->is_open() && u->as(d).get_page() == 1,
            "Custom... opened the sheet on New abstraction");
    u->need(UA7::items(u->ps(d).get_abstraction_items()).size() == it.size() &&
                u->ps(d).get_abstraction() == UA7::preset("default"),
            "the choice stays on Default");
    u->h.record("ua7-picker", u->ok, u->verdict(std::string(u->ps(d).get_abstraction_detail())));
    return true;
  }, 40);

  // ---- New abstraction: the fields, the estimates, Build (a click).
  add("ua7-new", [u] {
    Document* d = u->pf;
    if (!u->alive(d) || !d->abstractions()->is_open()) return true;
    auto& g = u->as(d);
    if (u->phase == 0) {
      g.invoke_field_edited(M::kName, slint::SharedString(kName));
      g.invoke_field_edited(M::kFlop, slint::SharedString("100"));
      g.invoke_field_edited(M::kTurn, slint::SharedString("100"));
      g.invoke_field_edited(M::kRiver, slint::SharedString("300"));
      g.invoke_field_edited(M::kUpdates, slint::SharedString("20"));
      g.invoke_field_edited(M::kRiver, slint::SharedString("1"));  // out of range first
      u->phase = 1;
      return false;
    }
    if (u->phase == 1) {
      u->start();
      const auto msgs = UA7::items(g.get_messages());
      u->need(msgs.size() == M::kFieldCount && msgs[M::kRiver] == "A whole number from 2 to 65,535." && !g.get_can_build(),
              "an out-of-range count: its message, no Build");
      g.invoke_field_edited(M::kRiver, slint::SharedString("300"));
      const auto est = g.get_estimates();
      std::string rows;
      bool time = false, store = false;
      for (size_t i = 0; est && i < est->row_count(); ++i) {
        const auto r = *est->row_data(i);
        rows += std::string(r.label) + ": " + std::string(r.value) + "; ";
        time = time || std::string(r.label) == "Build time";
        store = store || std::string(r.label) == "Blueprint store";
      }
      u->need(time && store, "the estimates: time, memory, file, the spot's store (" + rows + ")");
      u->need(g.get_can_build() && g.get_show_use() && g.get_use_when_built() && g.get_solve_when_built(),
              "Build offered; Use and Solve when built on");
      u->h.info("ua7-new", rows);
      d->abstractions()->redraw();
      u->h.grab(d->window()->window(), 991);
      u->phase = 2;
      return false;
    }
    if (u->phase == 2) {
      u->h.shot(d->window()->window(), "ua7_sheet_new.png");
      u->h.clear_events();
      u->press(d, abs_geo::kBuild, "ua7-new", [&] { g.invoke_build(); });
      u->phase = 3;
      return false;
    }
    if (!u->h.saw("abstractions:build:" + std::string(kName)) && u->h.waited() < 30) return false;
    u->need(u->h.saw("abstractions:build:" + std::string(kName)) && u->model().abstraction_builds().busy(),
            "Build clicked: the build runs");
    u->need(d->preflop_tab()->model().pending_build() != 0, "the document waits on it");
    u->h.record("ua7-new", u->ok, u->verdict("building"));
    u->phase = 0;
    return true;
  }, 60);

  // ---- The strip and the Postflop section while it runs; the end: library, document, picker, solve.
  add("ua7-build", [u] {
    Document* d = u->pf;
    if (!u->alive(d)) return true;
    auto& g = u->as(d);
    const auto snap = u->model().abstraction_builds().snapshot();
    if (snap.running()) {
      const double f = g.get_strip_fraction();
      u->monotone = u->monotone && f + 1e-9 >= u->last_fraction;
      u->last_fraction = f;
      // The phase as reported (not clamped like the percentage): never goes back.
      u->ordered = u->ordered && snap.phase >= u->last_phase;
      u->last_phase = std::max(u->last_phase, snap.phase);
      const std::string ph(g.get_strip_phase());
      if (!ph.empty() && u->phases.find(ph) == std::string::npos) u->phases += ph + "|";
      if (std::string(u->ps(d).get_abstraction_state()) == "Building" && u->ps(d).get_abstraction_can_cancel()) {
        if (!u->building_seen) u->h.shot(d->window()->window(), "ua7_sheet_building.png");
        u->building_seen = true;
      }
      return false;
    }
    if (!u->h.saw_prefix("abstractions:ended:") || (!u->h.saw("abstractions:solve") && u->h.waited() < 200)) return false;
    u->start();
    u->need(snap.state == gs::app::AbstractionTaskState::kDone, "the build ended done (" + snap.status.message + ")");
    u->need(u->monotone && u->last_fraction > 0, "the strip's percentage never went back");
    u->need(u->ordered && u->last_phase >= 3, "the phases came in order");
    u->need(u->building_seen, "the Postflop section showed Building with Cancel");
    u->need(u->h.saw("abstractions:ended:done:own"), "this window saw its build end");
    u->fp = snap.result.fingerprint;
    const auto* e = u->model().abstraction_library().find(u->fp);
    u->need(e && e->name == kName && e->state == AbstractionEntryState::kBuilt && e->file && !e->file->full_size,
            "the library lists it (test tables)");
    u->need(fs::exists(snap.result.path) && snap.result.path.starts_with(u->cache.string()), "its file in the cache");
    u->need(u->doc_fp(d) == u->fp && d->workspace()->document().undo_stack().undo_title() == "Undo Change Card Abstraction",
            "the document names it (one undo step)");
    const auto it = UA7::items(u->ps(d).get_abstraction_items());
    const int at = UA7::index_of(it, kName);
    u->need(at >= int(gs::api::abstraction_presets().size()) && u->ps(d).get_abstraction() == at,
            "the picker lists and shows it");
    u->need(std::string(g.get_strip_title()).starts_with("Built " + std::string(kName)), "the strip says Built");
    u->need(u->h.saw("abstractions:solve") && (u->h.saw("command:tree.build") || u->h.saw("command:solver.go")),
            "Solve when built started the job");
    u->h.record("ua7-build", u->ok, u->verdict("phases " + u->phases + " " + gs::app::short_fingerprint(u->fp)));
    u->h.shot(d->window()->window(), "ua7_sheet_built.png");
    return true;
  }, 400);

  // ---- Cancel (a click) of a second build: nothing written.
  add("ua7-cancel", [u] {
    Document* d = u->pf;
    if (!u->alive(d)) return true;
    auto& g = u->as(d);
    if (u->phase == 0) {
      if (d->workspace()->job().state() == gs::api::JobState::kRunning) d->command("solver.stop");
      if (!d->abstractions()->is_open()) d->command("abstraction.new");
      g.invoke_start_chosen(UA7::preset("b500"));
      g.invoke_when_built_set(0, false);
      u->h.clear_events();
      u->press(d, abs_geo::kBuild, "ua7-cancel", [&] { g.invoke_build(); });
      u->phase = 1;
      return false;
    }
    if (u->phase == 1) {
      const auto s = u->model().abstraction_builds().snapshot();
      if (!(s.running() && s.phase >= 2) && u->h.waited() < 60) return false;
      d->abstractions()->redraw();
      u->h.grab(d->window()->window(), 991);
      u->phase = 2;
      return false;
    }
    if (u->phase == 2) {
      u->press(d, abs_geo::kCancel, "ua7-cancel", [&] { g.invoke_cancel_build(); });
      u->phase = 3;
      return false;
    }
    if (!u->h.saw_prefix("abstractions:ended:") && u->h.waited() < 60) return false;
    u->start();
    const auto s = u->model().abstraction_builds().snapshot();
    u->need(u->h.saw("abstractions:cancel") && s.state == gs::app::AbstractionTaskState::kCancelled,
            "Cancel clicked: Cancelled");
    u->need(u->gsabs_files() == 1 && u->no_leftovers(), "no file, no marker, no temporary file");
    u->need(std::string(g.get_strip_title()).starts_with("Cancelled"), "the strip says Cancelled");
    u->need(u->doc_fp(d) == u->fp, "the document keeps its abstraction");
    u->h.record("ua7-cancel", u->ok, u->verdict(std::string(g.get_strip_title())));
    u->phase = 0;
    return true;
  }, 120);

  // ---- Library: the entry, rename, delete (asks), build again, Use.
  add("ua7-library", [u] {
    Document* d = u->pf;
    if (!u->alive(d)) return true;
    auto& g = u->as(d);
    if (u->phase == 0) {
      if (!d->abstractions()->is_open()) d->command("abstraction.library");
      g.invoke_page_set(0);
      g.invoke_row_clicked(u->row_of(d, kName));
      u->start();
      u->need(g.get_selected() >= 0 && std::string(g.get_rows()->row_data(size_t(g.get_selected()))->state) == "Test tables",
              "selected, Test tables");
      g.invoke_name_edited(slint::SharedString(kRenamed));
      d->abstractions()->redraw();
      u->h.grab(d->window()->window(), 991);
      u->phase = 1;
      return false;
    }
    if (u->phase == 1) {
      u->h.shot(d->window()->window(), "ua7_sheet_library.png");
      u->press(d, abs_geo::kRename, "ua7-library", [&] { g.invoke_rename(); });
      u->phase = 2;
      return false;
    }
    if (u->phase == 2) {
      if (!u->h.saw("abstractions:rename:" + std::string(kRenamed)) && u->h.waited() < 30) return false;
      const auto* e = u->model().abstraction_library().find(u->fp);
      u->need(e && e->name == kRenamed, "renamed in the library");
      u->need(UA7::index_of(UA7::items(u->ps(d).get_abstraction_items()), kRenamed) >= 0, "the picker follows");
      u->press(d, abs_geo::kDelete, "ua7-library", [&] { g.invoke_delete(); });
      u->phase = 3;
      return false;
    }
    if (u->phase == 3) {
      if (std::string(g.get_confirm()).empty() && u->h.waited() < 40) return false;
      u->need(std::string(g.get_confirm()).find("Delete the file") != std::string::npos, "Delete asks first");
      d->abstractions()->redraw();
      u->h.grab(d->window()->window(), 991);
      u->phase = 4;
      return false;
    }
    if (u->phase == 4) {
      u->press(d, abs_geo::kConfirmDelete, "ua7-library", [&] { g.invoke_delete_answer(true); });
      u->phase = 5;
      return false;
    }
    if (u->phase == 5) {
      if (!u->h.saw_prefix("abstractions:delete:") && u->h.waited() < 60) return false;
      const auto* e = u->model().abstraction_library().find(u->fp);
      u->need(e && e->state == AbstractionEntryState::kNotBuilt && e->spec && u->gsabs_files() == 0,
              "the file deleted, the entry Not built with its settings");
      u->need(std::string(g.get_delete_label()) == "Remove" && g.get_can_build_selected(), "Remove and Build offered");
      u->need(std::string(u->ps(d).get_abstraction_state()) == "Missing" && u->ps(d).get_abstraction_can_build(),
              "the Postflop section: Missing, Build");
      u->h.clear_events();
      d->abstractions()->redraw();
      u->h.grab(d->window()->window(), 991);
      u->phase = 6;
      return false;
    }
    if (u->phase == 6) {
      u->press(d, abs_geo::kBuildSelected, "ua7-library", [&] { g.invoke_build_selected(); });
      u->phase = 7;
      return false;
    }
    if (u->phase == 7) {
      if (!u->h.saw_prefix("abstractions:ended:") && u->h.waited() < 200) return false;
      const auto s = u->model().abstraction_builds().snapshot();
      u->need(s.state == gs::app::AbstractionTaskState::kDone && s.result.fingerprint == u->fp,
              "built again from the library: the same fingerprint");
      const auto* e = u->model().abstraction_library().find(u->fp);
      u->need(e && e->state == AbstractionEntryState::kBuilt && e->name == kRenamed, "Built again, its name kept");
      // Use on Bring-up.
      g.invoke_row_clicked(0);
      d->abstractions()->redraw();
      u->h.grab(d->window()->window(), 991);
      u->h.clear_events();
      u->phase = 8;
      return false;
    }
    if (u->phase == 8) {
      u->press(d, abs_geo::kUse, "ua7-library", [&] { g.invoke_use(); });
      u->phase = 9;
      return false;
    }
    if (!u->h.saw_prefix("abstractions:use:") && u->h.waited() < 40) return false;
    u->need(u->h.saw("abstractions:use:changed") && !d->abstractions()->is_open(), "Use clicked: the sheet closed");
    u->need(u->doc_fp(d) == gs::api::abstraction_presets()[0].fingerprint &&
                d->workspace()->document().undo_stack().undo_title() == "Undo Change Card Abstraction" &&
                u->ps(d).get_abstraction() == 0,
            "Bring-up in the document (one undo step), the picker shows it");
    u->h.record("ua7-library", u->ok, u->verdict("rename, delete, build again, use"));
    u->phase = 0;
    return true;
  }, 400);

  // ---- Import… (the scripted dialog): a copy of the file back into the cache.
  add("ua7-import", [u] {
    Document* d = u->pf;
    if (!u->alive(d)) return true;
    if (u->phase == 0) {
      const auto* e = u->model().abstraction_library().find(u->fp);
      const fs::path src = e && e->file ? fs::path(e->file->path) : fs::path();
      const fs::path copy = u->h.docs / "ua7_import" / "copy.gsabs";
      std::error_code ec;
      fs::create_directories(copy.parent_path(), ec);
      fs::copy_file(src, copy, fs::copy_options::overwrite_existing, ec);
      fs::remove(src, ec);
      u->model().abstraction_library().refresh();
      d->command("abstraction.library");
      u->h.answer_dialog(copy);
      u->h.clear_events();
      u->as(d).invoke_import();
      u->phase = 1;
      return false;
    }
    if (!u->h.saw_prefix("abstractions:ended:") && u->h.waited() < 100) return false;
    u->start();
    const auto* e = u->model().abstraction_library().find(u->fp);
    u->need(u->h.saw("abstractions:import:copy.gsabs") && u->h.saw("abstractions:ended:done:own"), "imported");
    u->need(e && e->state == AbstractionEntryState::kBuilt && e->file &&
                fs::path(e->file->path).parent_path() == u->cache,
            "back in the cache, Built");
    u->h.record("ua7-import", u->ok, u->verdict(e && e->file ? fs::path(e->file->path).filename().string() : "-"));
    u->phase = 0;
    return true;
  }, 120);

  // ---- The Postflop section's Build and Cancel build; the menu; Quit asks while a build runs.
  add("ua7-section-build", [u] {
    Document* d = u->pf;
    if (!u->alive(d)) return true;
    if (u->phase == 0) {
      if (d->abstractions()->is_open()) d->abstractions()->close();
      // The document on Default (missing in the gate's cache): Build in the section.
      d->window()->global<TreeState>().invoke_choice_set("pf.abstraction", UA7::preset("default"));
      u->h.clear_events();
      u->ps(d).invoke_abstraction_action("abstraction.build");
      u->phase = 1;
      return false;
    }
    if (u->phase == 1) {
      if (std::string(u->ps(d).get_abstraction_state()) != "Building" && u->h.waited() < 40) return false;
      u->start();
      u->need(u->h.saw("pf-abstraction:abstraction.build") && u->h.saw_prefix("abstractions:build:Default"),
              "Build in the section started the preset's build");
      u->need(std::string(u->ps(d).get_abstraction_state()) == "Building" && u->ps(d).get_abstraction_can_cancel(),
              "Building, Cancel build offered (" + std::string(u->ps(d).get_abstraction_detail()) + ")");
      // Quit while it runs: asked first; Keep Building keeps it.
      u->h.app->request_quit();
      u->need(u->h.app->confirm_open() && u->h.saw("confirm:Quit and cancel the card abstraction build?"),
              "Quit asks first");
      u->h.app->answer_confirm(DialogChoice::kCancel);
      u->need(u->model().abstraction_builds().busy() && u->alive(d), "Keep Building: the build and the window stay");
      u->ps(d).invoke_abstraction_action("abstraction.cancel");
      u->phase = 2;
      return false;
    }
    if (u->model().abstraction_builds().busy() && u->h.waited() < 80) return false;
    const auto s = u->model().abstraction_builds().snapshot();
    u->need(s.state == gs::app::AbstractionTaskState::kCancelled, "Cancel build: cancelled");
    if (u->h.waited() < 6) return false;  // the section's next read
    u->need(std::string(u->ps(d).get_abstraction_state()) == "Missing" && u->no_leftovers(), "Missing again, no marker");
    // Solve ▸ Card Abstractions… opens the library (any window).
    const auto c = find_shell_command("solver.abstractions");
    u->need(c && c->available() && c->title == "Card Abstractions...", "the menu entry");
    u->h.clear_events();
    d->command("solver.abstractions");
    u->need(u->h.saw("abstractions:open:library") && d->abstractions()->is_open() && u->as(d).get_page() == 0,
            "Solve ▸ Card Abstractions… opened the library");
    u->h.chord(d->window()->window(), gs::app::Shortcut{"Escape"});
    u->h.record("ua7-section-build", u->ok, u->verdict(std::string(u->ps(d).get_abstraction_detail())));
    u->phase = 0;
    return true;
  }, 160);
  // ---- Review of UA7. "Use in this document when built" yields to a choice made while the build runs: no switch,
  // no solve. A window that starts a build and closes (others open) closes without a question; the build goes on
  // and the library records it. The last window's close asks the Quit question instead (App::last_open decides).
  add("ua7-superseded", [u] {
    Document* d = u->pf;
    if (!u->alive(d)) return true;
    auto& g = u->as(d);
    if (u->phase == 0) {
      if (d->workspace()->job().state() == gs::api::JobState::kRunning) d->command("solver.stop");
      d->command("abstraction.new");
      g.invoke_field_edited(M::kName, slint::SharedString("Gate superseded"));
      g.invoke_field_edited(M::kFlop, slint::SharedString("120"));
      g.invoke_field_edited(M::kTurn, slint::SharedString("120"));
      g.invoke_field_edited(M::kRiver, slint::SharedString("120"));
      g.invoke_field_edited(M::kUpdates, slint::SharedString("20"));
      g.invoke_when_built_set(0, true);
      g.invoke_when_built_set(1, true);
      u->h.clear_events();
      g.invoke_build();
      u->build_id = u->model().abstraction_builds().snapshot().id;
      u->phase = 1;
      return false;
    }
    if (u->phase == 1) {
      u->start();
      u->need(u->model().abstraction_builds().busy() && d->preflop_tab()->model().pending_build() == u->build_id,
              "the build runs, the document waits on it");
      d->abstractions()->close();
      // The user picks Bring-up while it builds.
      d->window()->global<TreeState>().invoke_choice_set("pf.abstraction", UA7::preset("bringup"));
      u->need(d->preflop_tab()->model().pending_build() == 0 &&
                  u->doc_fp(d) == gs::api::abstraction_presets()[0].fingerprint,
              "the choice supersedes the pending build");
      u->phase = 2;
      return false;
    }
    if (!u->h.saw_prefix("abstractions:ended:") && u->h.waited() < 200) return false;
    u->need(u->h.saw("abstractions:used:superseded") && !u->h.saw("abstractions:solve") &&
                !u->h.saw("command:tree.build"),
            "the end left the document alone and did not solve");
    u->need(u->doc_fp(d) == gs::api::abstraction_presets()[0].fingerprint && u->ps(d).get_abstraction() == 0,
            "the document keeps Bring-up");
    const auto s = u->model().abstraction_builds().snapshot();
    const auto* e = u->model().abstraction_library().find(s.result.fingerprint);
    u->need(s.state == gs::app::AbstractionTaskState::kDone && e && e->name == "Gate superseded",
            "the library has the new one");
    u->h.record("ua7-superseded", u->ok, u->verdict(gs::app::short_fingerprint(s.result.fingerprint)));
    u->phase = 0;
    return true;
  }, 300);
  add("ua7-window-close", [u] {
    Document* d = u->pf;
    if (!u->alive(d)) return true;
    if (u->phase == 0) {
      u->pf2 = u->h.app->new_game(GameKind::kPreflop, false);
      u->phase = 1;
      return false;
    }
    Document* d2 = u->pf2;
    if (u->phase == 1) {
      if (!u->alive(d2) || !d2->abstractions()) {
        u->h.record("ua7-window-close", false, "no second preflop window");
        return true;
      }
      u->start();
      // The predicate: the last open document (the others closing or none).
      u->need(App::last_open(*d2, {d2}) && !App::last_open(*d2, u->h.app->documents()),
              "last_open: alone yes, beside the others no");
      d2->command("abstraction.new");
      auto& g = u->as(d2);
      g.invoke_field_edited(M::kName, slint::SharedString("Gate closed window"));
      g.invoke_field_edited(M::kFlop, slint::SharedString("130"));
      g.invoke_field_edited(M::kTurn, slint::SharedString("130"));
      g.invoke_field_edited(M::kRiver, slint::SharedString("130"));
      g.invoke_when_built_set(0, false);
      u->h.clear_events();
      g.invoke_build();
      u->build_id = u->model().abstraction_builds().snapshot().id;
      u->phase = 2;
      return false;
    }
    if (u->phase == 2) {
      u->need(u->model().abstraction_builds().busy(), "the second window's build runs");
      d2->command("file.close");
      u->phase = 3;
      return false;
    }
    if (u->phase == 3) {
      // An unsaved new document may ask to save: Don't Save. Never the Quit question (other windows are open).
      if (u->h.app->confirm_open() && !u->h.saw("confirm:Quit and cancel the card abstraction build?"))
        u->h.app->answer_confirm(DialogChoice::kDestructive);
      if (u->alive(d2) && u->h.waited() < 30) return false;
      u->need(!u->alive(d2), "the window closed");
      u->need(!u->h.saw("confirm:Quit and cancel the card abstraction build?") && !u->h.saw("close-asks-quit"),
              "no Quit question while other windows are open");
      u->need(u->model().abstraction_builds().busy() || u->model().abstraction_builds().finished(u->build_id),
              "the build goes on");
      u->pf2 = nullptr;
      u->phase = 4;
      return false;
    }
    // The remaining window's poll records it (AppModel::poll_abstractions).
    const auto f = u->model().abstraction_builds().finished(u->build_id);
    const auto* e = f ? u->model().abstraction_library().find(f->result.fingerprint) : nullptr;
    if (!(e && e->recorded) && u->h.waited() < 250) return false;
    u->need(f && f->state == gs::app::AbstractionTaskState::kDone, "the build ended done");
    u->need(e && e->name == "Gate closed window" && e->state == AbstractionEntryState::kBuilt,
            "the remaining window's poll recorded it in the library");
    u->h.record("ua7-window-close", u->ok, u->verdict(f ? gs::app::short_fingerprint(f->result.fingerprint) : "-"));
    u->phase = 0;
    return true;
  }, 300);
  add("ua7-close", [u] {
    Document* d = u->pf;
    if (u->alive(d) && d->abstractions()->is_open() && u->h.waited() < 10) return false;
    if (u->alive(d) && d->abstractions()->is_open()) {
      u->h.info("ua7-close", "Escape did not reach the sheet: Close instead");
      u->as(d).invoke_close();
    }
    u->h.record("ua7-close", !u->alive(d) || !d->abstractions()->is_open(), "the sheet closed");
    if (u->alive(d)) d->close_now();
    u->pf = nullptr;
    u->restore();
    return true;
  }, 20);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(2350, "ua7", add_ua7_steps);

}  // namespace isolver
