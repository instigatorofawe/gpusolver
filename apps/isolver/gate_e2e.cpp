#include "gate_e2e.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#include "app.h"
#include "app.hpp"
#include "app/cards.hpp"
#include "app/file_io.hpp"
#include "app/line_view.hpp"
#include "app/views.hpp"
#include "compare_nodes_controller.hpp"
#include "document.hpp"
#include "file_dialog.hpp"
#include "node_lock_controller.hpp"
#include "platform.hpp"
#include "shell_catalog.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace fs = std::filesystem;
namespace kc = slint::platform::key_codes;
using gs::api::JobState;

namespace {

constexpr int kTickMs = 150;
constexpr int kSolveTicks = 100;  // Stop after ~15 s if the target is not reached by then
// A given spot (S3b) solves to each target without a limit; its save and reopen may take a while (S4).
constexpr int kSpotSolveTicks = 1000000, kSpotFileTicks = 4000;
constexpr int kWindowTicks = 60;  // up to ~9 s for the window's first frame

// The tree tab's Build, Go and Stop (TreeState.control-probes slots, tree_tab.hpp).
constexpr int kBuild = tree_slot::kBuild, kGo = tree_slot::kGo, kStop = tree_slot::kStop;

// A small flop spot: two-tone QsJh2h (diamonds and clubs are interchangeable, so a turn 7c is solved as 7d),
// narrow ranges and the S3 sizes. Its tree and ranges are expressible with bench/solve's flags (the
// comparison in gui_s2_integration.md):
//   solve --board QsJh2h --pot 55 --stack 975 --flop-bet 33% --flop-raise "" --turn-bet 75% --turn-raise 3x
//         --river-bet 75% --river-raise 3x --oop-range <BB> --ip-range <BTN> --targets 0.1
constexpr const char* kOopRange = "AA,KK,QQ,JJ,TT,AQs,AJs,KQs,KJs,QJs,JTs,AKo,AQo";
constexpr const char* kIpRange = "AA,KK,QQ,TT,99,AKs,AQs,KQs,QJs,JTs,T9s,AKo,AQo,KQo";
constexpr double kTargetPct = 0.1;

nlohmann::json e2e_spotdoc() {
  using nlohmann::json;
  auto sizes = [](const char* bet, const char* raise) {
    return json::array({{{"seat", "BB"}, {"bet", bet}, {"raise", raise}}, {{"seat", "BTN"}, {"bet", bet}, {"raise", raise}}});
  };
  json spot = {
      {"schema", "gs.spot/2"},
      {"game", {{"variant", "nlhe"}, {"bb", 10}, {"rake", {{"pct", 0}, {"cap", nullptr}}}, {"chip_unit", 1}}},
      {"seats", json::array({{{"id", "BB"}, {"stack", 975}, {"committed", 27.5}, {"range", kOopRange}},
                             {{"id", "BTN"}, {"stack", 975}, {"committed", 27.5}, {"range", kIpRange}}})},
      {"start", {{"street", "flop"}, {"board", "QsJh2h"}, {"pot", 55}}},
      {"tree",
       {{"kind", "sizes"},
        {"syntax", "pio"},
        {"sizes", {{"flop", sizes("33", "")}, {"turn", sizes("75", "3x")}, {"river", sizes("75", "3x")}, {"donk", {{"turn", ""}, {"river", ""}}}}},
        {"add_allin_spr", 1.5},
        {"force_allin_spr", 0.15},
        {"merging", 0.1},
        {"allin_threshold_pct_stack", nullptr},
        {"add_allin", nullptr},
        {"raise_cap", nullptr},
        {"cap_mode", "nl"},
        {"dont_3bet", false},
        {"force_flop", "none"},
        {"min_bet", nullptr},
        {"one_size_after_raise", nullptr},
        {"edits", json::array()}}}};
  return {{"schema", "gs.spotdoc/2"},
          {"name", "E2E small flop QsJh2h"},
          {"spot", spot},
          {"engine", {{"engine_id", "hu_postflop"}, {"threads", 0}, {"perf", "balanced"}, {"options", {{"backend", "hybrid"}, {"isomorphism", true}}}}},
          {"targets", {{"target_metric", kTargetPct}, {"max_iterations", 3000}, {"max_seconds", 0}}},
          {"solutions", json::array()},
          {"ui", {{"last_path", "-"}, {"view", "tab=tree&mode=strategy&grid=actor&units=chips"}}}};
}

slint::SharedString u8(std::u8string_view s) { return slint::SharedString(s); }

void press(slint::Window& w, const slint::SharedString& k) {
  w.dispatch_key_press_event(k);
  w.dispatch_key_release_event(k);
}

void chord(slint::Window& w, const gs::app::Shortcut& s) {
  std::vector<slint::SharedString> mods;
  if (s.primary) mods.push_back(u8(kc::Control));
  if (s.control) mods.push_back(u8(kc::Meta));
  if (s.alt) mods.push_back(u8(kc::Alt));
  if (s.shift) mods.push_back(u8(kc::Shift));
  for (const auto& m : mods) w.dispatch_key_press_event(m);
  std::string k(s.key);
  if (k.size() == 6 && k.starts_with("Digit")) k = k.substr(5);
  else if (k == "UpArrow") k = std::string(reinterpret_cast<const char*>(kc::UpArrow.data()), kc::UpArrow.size());
  else if (k == "OpenBracket") k = "[";
  else if (k.size() == 1) k[0] = char(std::tolower(static_cast<unsigned char>(k[0])));
  press(w, slint::SharedString(k));
  for (auto it = mods.rbegin(); it != mods.rend(); ++it) w.dispatch_key_release_event(*it);
}

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
}

std::string fmt(double v, int decimals = 4) {
  char b[64];
  std::snprintf(b, sizeof b, "%.*f", decimals, v);
  return b;
}

std::string spot_stem(const E2EOptions& o) { return o.spot.empty() ? "e2e_flop" : o.spot.stem().string(); }

std::vector<double> spot_targets(const E2EOptions& o) {
  if (o.spot.empty()) return {kTargetPct};
  if (!o.targets.empty()) return o.targets;
  return {1.0, 0.5, 0.3};
}

double since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

struct E2E {
  E2E(App& a, std::string d, E2EOptions o)
      : app(a), dir(std::move(d)), docs(fs::path(dir) / "docs"), opts(std::move(o)), stem(spot_stem(opts)),
        targets(spot_targets(opts)), spot_mode(!opts.spot.empty()) {}
  App& app;
  std::string dir;
  fs::path docs;
  E2EOptions opts;
  std::string stem;             // the spot's file name: docs/<stem>.ispot, docs/<stem>.isol
  std::vector<double> targets;  // Go to each in turn
  bool spot_mode;               // a given spot (S3b), not the built-in small flop
  // Per target (spot mode): Go clicked -> Finished.
  struct TargetRun {
    double target = 0, exploitability_pct = -1, engine_s = 0, wall_s = 0, ms_per_iteration = 0;
    uint32_t iterations = 0;
    std::string stop_reason;
  };
  std::vector<TargetRun> runs;
  size_t target_i = 0;
  bool go_pending = false;  // Go clicked; the job has not been seen leaving Finished yet
  uint32_t go_iteration = 0;
  std::chrono::steady_clock::time_point build_clicked, go_clicked;
  double build_wall_s = 0, save_wall_s = 0, reopen_wall_s = 0, full_save_wall_s = 0;
  uint32_t continued_from_iteration = 0, continued_to_iteration = 0;
  std::string saved_link;  // L2: Copy Link to Node after the save (the live window), then in the reopened one
  std::chrono::steady_clock::time_point save_clicked, open_clicked;
  std::vector<std::string> events, lines;
  int failures = 0;
  slint::Timer timer;
  std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  std::shared_ptr<bool> rendered = std::make_shared<bool>(false);  // the spot window drew a frame
  bool notifier = false;                                           // the renderer reports its frames
  size_t step = 0;
  int waited = 0;
  struct Step {
    std::string name;
    std::function<bool()> run;
    int max_ticks = 60;
  };
  std::vector<Step> steps;
  Document* A = nullptr;  // the spot
  Document* D = nullptr;  // the saved Standard .isol in browse mode
  Document* F = nullptr;  // U5: the saved Full .isol, reopened and continued
  ScriptedDialogs* scripted = nullptr;
  size_t docs_before = 0;
  // Collected along the way.
  std::string estimate_rows;
  uint32_t iterations = 0;
  double exploitability_pct = -1;
  std::string backend, stop_reason;
  std::vector<double> root_ev, reopened_ev;
  std::string iso_path, rep_path;
  std::vector<double> iso_freq, iso_ev;
  int iso_card = -1, rep_card = -1, plain_card = -1;
  std::string check_label;

  void record(const std::string& feature, bool pass, const std::string& detail) {
    char buf[1200];
    std::snprintf(buf, sizeof buf, "GATE %-22s %s  %s", feature.c_str(), pass ? "PASS" : "FAIL", detail.c_str());
    lines.emplace_back(buf);
    failures += !pass;
    std::printf("%s\n", buf);
    std::fflush(stdout);
  }
  void info(const std::string& feature, const std::string& detail) {
    char buf[1200];
    std::snprintf(buf, sizeof buf, "GATE %-22s INFO  %s", feature.c_str(), detail.c_str());
    lines.emplace_back(buf);
    std::printf("%s\n", buf);
    std::fflush(stdout);
  }
  bool saw(const std::string& e) const {
    for (const auto& x : events)
      if (x == e) return true;
    return false;
  }
  slint::Window& win(Document* d) { return d->window()->window(); }
  void shot(Document* d, const std::string& name) {
    std::string err;
    const bool ok = snapshot_window(win(d), dir + "/" + name, &err);
    info("screenshot", name + (ok ? " written" : " failed: " + err));
  }
  bool alive(Document* d) const {
    for (auto* x : app.documents())
      if (x == d) return true;
    return false;
  }
  void shortcut(Document* d, std::string_view id) {
    if (auto c = find_shell_command(id)) chord(win(d), c->shortcut);
  }
  // A control of the tree tab (TreeState.control-probes, tree_tab.hpp tree_slot).
  void at(int slot) {
    const auto r = tree_probe_rect(A->window()->global<TreeState>(), slot);
    click(win(A), r.cx(), r.cy());
  }
  // Before Build: make sure the control is on screen. Since L3 the Build / Go / Stop row sits under the left
  // column's scrolling editor (not inside it), so it is visible at once whatever the estimate's rows (S4 with
  // CUDA's GPU memory rows pushed the old Calculation panel's row out of an 840 px window). Should a later
  // layout put it inside a scroll area again, the wheel there brings it to the window's middle; the click
  // follows on a later tick. False while scrolling, at most 3 ticks.
  bool reveal(int slot) {
    const auto r = tree_probe_rect(A->window()->global<TreeState>(), slot);
    const float bottom = A->window()->get_status_y();  // the tab area ends at the status bar
    if ((r.y >= 0 && r.y + r.h <= bottom) || reveal_ticks >= 3) return true;
    ++reveal_ticks;
    const float sc = win(A).scale_factor() > 0 ? win(A).scale_factor() : 1.0f;
    const float mid = float(win(A).size().height) / sc / 2;
    const slint::LogicalPosition p(slint::Point<float>{r.cx(), mid});
    win(A).dispatch_pointer_move_event(p);
    win(A).dispatch_pointer_scroll_event(p, 0, mid - r.cy());
    win(A).dispatch_pointer_exit_event();
    return false;
  }
  int reveal_ticks = 0;
  const gs::api::NodeView* node(Document* d) const {
    const auto* s = d->browser().snapshot();
    return s && s->node().header.path == d->browser().path() && !d->browser().loading() ? &s->node() : nullptr;
  }
  // Presses the number key of the action whose label starts with `label` (display order, keys 1-9).
  bool take(const std::string& label) {
    const auto* s = A->browser().snapshot();
    if (!s) return false;
    for (size_t i = 0; i < s->grid.actions.size() && i < 9; ++i)
      if (s->grid.actions[i].label.starts_with(label)) {
        A->window()->invoke_focus_browser();
        press(win(A), slint::SharedString(std::to_string(i + 1)));
        return true;
      }
    return false;
  }

  void build_steps();
  bool tick() {
    if (step >= steps.size()) return false;
    auto& s = steps[step];
    if (!alive(A)) {
      record(s.name, false, "the scenario's document is gone");
      step = steps.size();
      return false;
    }
    if (s.run()) {
      ++step;
      waited = 0;
    } else if (++waited > s.max_ticks) {
      record(s.name, false, "timed out after " + std::to_string(waited * kTickMs) + " ms");
      ++step;
      waited = 0;
    }
    return step < steps.size();
  }
};

void E2E::build_steps() {
  auto add = [&](std::string name, std::function<bool()> f, int max_ticks = 60) {
    steps.push_back({std::move(name), std::move(f), max_ticks});
  };

  // ---- The window first. Slint creates the native window from the event loop, and on Linux it holds the
  // first windows back until the XDG desktop portal answers its appearance query, or for 500 ms when the
  // portal does not answer (a session bus without a working portal: ssh into a desktop install). Clicks
  // dispatched before then hit a layout that is never shown (at the window's minimum size), and Tab 1's
  // estimate can be ready sooner than that.
  add("e2e-window", [this] {
    if (notifier && !*rendered && waited < kWindowTicks) return false;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    const auto size = win(A).size();
    const float scale = win(A).scale_factor() > 0 ? win(A).scale_factor() : 1.0f;
    const std::string geometry = std::to_string(int(std::lround(float(size.width) / scale))) + " x " +
                                 std::to_string(int(std::lround(float(size.height) / scale))) + " (logical px)";
    info("e2e-window", !notifier ? "the renderer reports no frames: not waiting for the first one (" + geometry + ")"
                       : *rendered ? "first frame after about " + std::to_string(ms) + " ms, " + geometry
                                   : "no frame after " + std::to_string(ms) + " ms (window not composited?), " +
                                         geometry + "; continuing");
    return true;
  }, kWindowTicks + 1);

  // ---- Tab 1: the estimate (U3's Tree block with the engine's backend choice), Build, Go, Stop.
  add("e2e-estimate", [this] {
    auto* t = A->tree_tab();
    if (!t || waited < 2) return false;
    const auto& e = t->model().estimate();
    if (e.state != gs::app::EstimateView::State::kOk && e.state != gs::app::EstimateView::State::kWarning) return false;
    if (!reveal(kBuild)) return false;
    bool has_backend = false;
    for (const auto& r : e.rows) {
      estimate_rows += (estimate_rows.empty() ? "" : "; ") + r.label + " " + r.value;
      has_backend |= r.label == "backend";
    }
    record("e2e-estimate", A->tab() == gs::app::Tab::kTree && has_backend,
           "Tab 1 Tree block: '" + e.headline + "': " + estimate_rows +
               (e.warnings.empty() ? "" : " | notes: " + e.warnings.front()));
    shot(A, "e2e_tree_tab.png");
    events.clear();
    at(kBuild);
    build_clicked = std::chrono::steady_clock::now();
    return true;
  }, spot_mode ? 400 : 80);
  add("e2e-build", [this] {
    if (A->job().state() != JobState::kReady) return false;
    build_wall_s = since(build_clicked);
    record("e2e-build", saw("command:tree.build"),
           "Build Tree clicked -> Ready after " + fmt(build_wall_s, 2) + " s (" + A->job().status_line() + ")");
    events.clear();
    at(kGo);
    go_clicked = std::chrono::steady_clock::now();
    go_pending = true;
    go_iteration = 0;
    return true;
  }, spot_mode ? 4000 : 400);
  add("e2e-go", [this] {
    const auto st = A->job().state();
    if (go_pending) {  // a continued Go: wait until the job has left the previous Finished
      if (st == JobState::kRunning || A->job().progress().iteration > go_iteration) go_pending = false;
      else if (st == JobState::kFinished || st == JobState::kStopped || st == JobState::kReady) return false;
      else go_pending = false;
    }
    if (!spot_mode && st == JobState::kRunning && waited >= kSolveTicks) {
      at(kStop);  // a few seconds are enough for the scenario
      return true;
    }
    if (st != JobState::kFinished && st != JobState::kStopped) return false;
    if (!spot_mode) return true;
    // A given spot: this target's numbers, then Go again to the next one (Tab 1's accuracy field).
    const auto& p = A->job().progress();
    TargetRun r;
    r.target = targets[target_i];
    r.iterations = p.iteration;
    r.exploitability_pct = A->job().metric("exploitability_pct").value_or(-1);
    r.engine_s = p.elapsed_s;
    r.wall_s = since(go_clicked) + (runs.empty() ? 0.0 : runs.back().wall_s);
    r.ms_per_iteration = p.ms_per_iteration;
    r.stop_reason = p.stop_reason;
    runs.push_back(r);
    info("e2e-target", "Go to " + fmt(r.target, 2) + "% pot: " + std::string(gs::app::state_name(st)) + " at iteration " +
                           std::to_string(r.iterations) + ", " + fmt(r.exploitability_pct, 4) + "% pot, engine time " +
                           fmt(r.engine_s, 2) + " s, wall (cumulative, Go clicks to Finished) " + fmt(r.wall_s, 2) +
                           " s, " + fmt(r.ms_per_iteration, 1) + " ms/iteration (" + r.stop_reason + ")");
    if (st != JobState::kFinished || ++target_i >= targets.size()) return true;
    auto* t = A->tree_tab();
    // Tab 1's accuracy field, as typed (one keystroke with the whole text, then focus leaves the field).
    const bool edited = t && t->model().edit("calc.accuracy", fmt(targets[target_i], 4));
    if (t) t->model().end_edit();
    if (!edited) {
      record("e2e-go", false, "cannot set Tab 1's accuracy to " + fmt(targets[target_i], 4));
      return true;
    }
    events.clear();
    go_iteration = p.iteration;
    go_pending = true;
    go_clicked = std::chrono::steady_clock::now();
    at(kGo);
    return false;
  }, spot_mode ? kSpotSolveTicks : kSolveTicks + 20);
  add("e2e-solved", [this] {
    const auto st = A->job().state();
    if (st != JobState::kFinished && st != JobState::kStopped) return false;
    const auto& p = A->job().progress();
    iterations = p.iteration;
    exploitability_pct = A->job().metric("exploitability_pct").value_or(-1);
    backend = p.backend;
    stop_reason = p.stop_reason;
    record("e2e-go", saw("command:solver.go") && iterations > 0,
           "Go clicked -> " + std::string(gs::app::state_name(st)) + " after " + std::to_string(iterations) +
               " iterations, " + fmt(exploitability_pct, 3) + "% pot, backend " + backend + " (" + stop_reason + ")");
    shot(A, "e2e_solved.png");
    shortcut(A, "view.tab.browser");
    return true;
  }, 40);

  // ---- The browser: root strategy, values, actions, the card picker.
  add("e2e-root", [this] {
    const auto* n = node(A);
    if (A->tab() != gs::app::Tab::kBrowser || !n || A->browser().path() != "-") return false;
    const auto& vb = A->window()->global<ViewsBridge>();
    int in_range = 0;
    const auto cells = vb.get_grid_cells();
    for (size_t i = 0; i < cells->row_count(); ++i) in_range += cells->row_data(i)->state == 0;
    bool mixed = false;  // the solved strategy is not the uniform starting one
    for (double f : n->action_freq) mixed |= std::abs(f - 1.0 / double(n->action_freq.size())) > 0.02;
    record("e2e-root-strategy",
           cells->row_count() == 169 && in_range > 0 && vb.get_actions()->row_count() >= 2 && mixed,
           "Browser tab (⌘1) at the root: 169 cells, " + std::to_string(in_range) + " in range, " +
               std::to_string(vb.get_actions()->row_count()) + " actions, range frequencies " +
               [&] {
                 std::string s;
                 for (double f : n->action_freq) s += (s.empty() ? "" : " / ") + fmt(f, 3);
                 return s;
               }());
    shot(A, "e2e_root.png");
    if (n->values_iteration != n->iteration || n->values_stale) shortcut(A, "nav.refresh");
    return true;
  });
  add("e2e-root-values", [this] {
    const auto* n = node(A);
    if (!n || n->seat_ev.size() != 2 || n->values_stale || n->values_iteration == 0) return false;
    root_ev = n->seat_ev;
    {
      // U7: the Range Explorer and the graph at the solved root (categories and equity from the engine).
      const auto& x = A->views().explorer();
      const auto& g = A->views().graph();
      const auto* s = A->browser().snapshot();
      double sum = 0, total = 0;
      for (const auto& grp : x.groups)
        if (grp.id == "made")
          for (const auto& r : grp.rows) sum += r.seats[0].combos;
      if (s && !s->node().seat_combos.empty()) total = s->node().seat_combos[0];
      record("e2e-u7-panels",
             s && !x.groups.empty() && x.groups.front().id == "made" && g.series.size() == 2 && g.note.empty() &&
                 (s->fields & gs::api::kCategories) && std::abs(sum - total) <= 1e-3 * std::max(1.0, total),
             std::to_string(x.row_count()) + " explorer rows (made hands sum " + fmt(sum) + " = OOP's " +
                 fmt(total) + " combos), " + std::to_string(g.series.size()) + " equity curves, legend '" +
                 (g.legend.empty() ? "" : g.legend.front().text) + "'");
    }
    record("e2e-root-values", std::isfinite(root_ev[0]) && std::isfinite(root_ev[1]),
           "root EV (chips) OOP " + fmt(root_ev[0]) + ", IP " + fmt(root_ev[1]) + " (sum " +
               fmt(root_ev[0] + root_ev[1]) + ", values @ it " + std::to_string(n->values_iteration) + ")");
    // OOP checks (number key), IP checks: the turn's chance node.
    check_label = "Check";
    if (!take(check_label)) record("e2e-actions", false, "no Check action at the root");
    return true;
  }, 120);
  add("e2e-action-1", [this] {
    if (!node(A) || A->browser().path() == "-") return false;
    if (!take("Check")) record("e2e-actions", false, "no Check for IP at " + A->browser().path());
    return true;
  });
  add("e2e-actions", [this] {
    // Two frames on the node: the line's columns are laid out and scrolled to the end (L2) before the click.
    if (!node(A) || A->browser().path() != "X/X" || waited < 2) return false;
    const auto boxes = A->browser().line_boxes();
    int box = -1;
    for (size_t i = 0; i < boxes.size(); ++i)
      if (boxes[i].kind == gs::app::LineBox::Kind::kChance) box = int(i);
    record("e2e-actions", box >= 0, "number keys: Check, Check -> " + A->browser().path() + " (the turn's chance node)");
    if (box < 0) return true;
    auto& w = *A->window();
    // The screenshot renders the window: the new column's card chip exists (a lazily built repeater
    // instance) before the click is hit-tested.
    shot(A, "e2e_chance.png");
    events.clear();
    // L2: chip columns; the card chip is the column's first chip.
    click(win(A), w.get_line_x() + float(box) * w.get_line_pitch() + w.get_line_card_width() / 2,
          w.get_line_y() + w.get_line_chip_top() + w.get_line_card_height() / 2);
    return true;
  });
  add("e2e-picker", [this] {
    const auto* p = A->browser().chance_pick();
    if (!p || p->loading || waited < 2) return false;
    // An isomorphic card: dealt on screen, solved as another suit's card.
    for (const auto& c : p->view.cards)
      if (c.state == gs::api::CardState::kIsomorphic && gs::app::card_rank(c.card) == 5) {  // a 7
        iso_card = c.card;
        rep_card = c.representative;
        break;
      }
    if (iso_card < 0)
      for (const auto& c : p->view.cards)
        if (c.state == gs::api::CardState::kIsomorphic) {
          iso_card = c.card;
          rep_card = c.representative;
          break;
        }
    shot(A, "e2e_card_picker.png");
    if (iso_card < 0 && spot_mode) {  // a rainbow flop: no turn card is isomorphic to another; browse a 7
      for (const auto& c : p->view.cards)
        if (c.state == gs::api::CardState::kDealt && (plain_card < 0 || gs::app::card_rank(c.card) == 5)) plain_card = c.card;
      if (plain_card >= 0)
        info("e2e-picker", "no isomorphic turn card on this flop; picking " + gs::app::card_name(plain_card));
    }
    const int pick = iso_card >= 0 ? iso_card : plain_card;
    if (pick < 0) {
      record("e2e-picker", false, "the turn picker shows no isomorphic card");
      return true;
    }
    auto& w = *A->window();
    const float px = w.get_nav_picker_x(), py = w.get_nav_picker_y(), pw = w.get_nav_picker_width(),
                ph = w.get_nav_picker_height();
    const float cw = (pw - 12 - 18 - 36) / 13, rh = (ph - 22 - 16 - 22 - 9) / 4;
    const int col = 12 - gs::app::card_rank(pick), row = 3 - gs::app::card_suit(pick);
    click(win(A), px + 6 + 18 + float(col) * (cw + 3) + cw / 2, py + 22 + 16 + float(row) * (rh + 3) + rh / 2);
    return true;
  });
  add("e2e-iso-card", [this] {
    if (iso_card < 0 && plain_card >= 0) {
      const auto* n = node(A);
      const std::string want = "X/X/D" + gs::app::card_name(plain_card);
      if (!n || A->browser().path() != want) return false;
      iso_path = n->header.path;
      record("e2e-picker", n->status.ok() && !n->action_freq.empty() && saw("nav-pick:" + gs::app::card_name(plain_card)),
             "click on the turn box -> picker; click on " + gs::app::card_name(plain_card) + " -> " + A->browser().path());
      shot(A, "e2e_iso_turn.png");
      return true;
    }
    if (iso_card < 0) return true;
    const auto* n = node(A);
    const std::string want = "X/X/D" + gs::app::card_name(iso_card);
    if (!n || A->browser().path() != want) return false;
    iso_path = n->header.path;
    iso_freq = n->action_freq;
    iso_ev = n->seat_ev;
    record("e2e-picker",
           n->status.ok() && !n->action_freq.empty() && n->resolved_path != n->header.path &&
               saw("nav-pick:" + gs::app::card_name(iso_card)),
           "click on the turn box -> picker; click on " + gs::app::card_name(iso_card) + " (isomorphic to " +
               gs::app::card_name(rep_card) + ") -> " + A->browser().path() + ", solved as " + n->resolved_path);
    shot(A, "e2e_iso_turn.png");
    rep_path = "X/X/D" + gs::app::card_name(rep_card);
    A->browser().go_to(rep_path);
    return true;
  });
  add("e2e-iso-compare", [this] {
    if (iso_card < 0) return true;
    const auto* n = node(A);
    if (!n || A->browser().path() != rep_path) return false;
    double d = 0;
    bool same_shape = n->action_freq.size() == iso_freq.size() && n->seat_ev.size() == iso_ev.size();
    for (size_t i = 0; same_shape && i < iso_freq.size(); ++i) d = std::max(d, std::abs(n->action_freq[i] - iso_freq[i]));
    for (size_t i = 0; same_shape && i < iso_ev.size(); ++i) d = std::max(d, std::abs(n->seat_ev[i] - iso_ev[i]));
    record("e2e-iso-compare", same_shape && d < 5e-3,
           iso_path + " and its representative " + rep_path + ": range frequencies and seat EVs agree (max diff " +
               fmt(d, 6) + ")");
    // Back (⌘[) to the isomorphic card.
    A->window()->invoke_focus_browser();
    shortcut(A, "nav.back");
    return true;
  });

  // ---- The views: EV and Equity heat maps, combo detail, NODE values.
  auto view_check = [this](const char* mode_cmd, const char* name, const char* png) {
    return [this, mode_cmd, name, png] {
      if (!node(A) || waited < 2) return false;
      const auto& vb = A->window()->global<ViewsBridge>();
      int values = 0;
      const auto cells = vb.get_grid_cells();
      for (size_t i = 0; i < cells->row_count(); ++i) values += cells->row_data(i)->state == 0 && !cells->row_data(i)->corner.empty();
      if (!vb.get_show_heat()) return false;
      record(name, vb.get_heat_stops()->row_count() >= 2 && values > 0 && saw(std::string("command:") + mode_cmd),
             std::string(mode_cmd) + " -> heat map (" + std::to_string(vb.get_heat_stops()->row_count()) +
                 " stops, '" + std::string(vb.get_heat_low()) + "' .. '" + std::string(vb.get_heat_high()) + "'), " +
                 std::to_string(values) + " cells with a value at " + A->browser().path());
      shot(A, png);
      return true;
    };
  };
  add("e2e-to-ev", [this] {
    if (!node(A) || (iso_card >= 0 && A->browser().path() != iso_path)) return false;
    events.clear();
    shortcut(A, "view.mode.ev");
    return true;
  });
  add("e2e-ev-view", view_check("view.mode.ev", "e2e-ev-view", "e2e_ev.png"));
  add("e2e-to-equity", [this] {
    events.clear();
    shortcut(A, "view.mode.equity");
    return true;
  });
  add("e2e-equity-view", view_check("view.mode.equity", "e2e-equity-view", "e2e_equity.png"));
  add("e2e-combo", [this] {
    shortcut(A, "view.mode.strategy");
    // Click the first in-range class of the actor's grid: the combo detail pins it.
    const auto& vb = A->window()->global<ViewsBridge>();
    const auto cells = vb.get_grid_cells();
    int cell = -1;
    for (size_t i = 0; i < cells->row_count() && cell < 0; ++i)
      if (cells->row_data(i)->state == 0) cell = int(i);
    if (cell < 0) {
      record("e2e-combo", false, "no in-range cell at " + A->browser().path());
      return true;
    }
    auto& w = *A->window();
    const float gx = w.get_grid_x(), gy = w.get_grid_y(), gw = w.get_grid_width(), gh = w.get_grid_height();
    click(win(A), gx + (float(cell % 13) + 0.5f) * gw / 13, gy + (float(cell / 13) + 0.5f) * gh / 13);
    check_label = std::string(cells->row_data(size_t(cell))->label);
    return true;
  });
  add("e2e-combo-check", [this] {
    if (waited < 2) return false;
    const auto& vb = A->window()->global<ViewsBridge>();
    const std::string title(vb.get_combo_title());
    record("e2e-combo", vb.get_combo_rows()->row_count() > 0 && title.find(check_label) != std::string::npos,
           "click on " + check_label + " -> combo detail '" + title + "' with " +
               std::to_string(vb.get_combo_rows()->row_count()) + " combos (" + std::string(vb.get_combo_caption()) + ")");
    shot(A, "e2e_combo.png");
    // NODE values.
    const auto seats = vb.get_node_seats();
    std::string s;
    bool ok = seats->row_count() == 2;
    for (size_t i = 0; i < seats->row_count(); ++i) {
      const auto r = *seats->row_data(i);
      s += (s.empty() ? "" : "; ") + std::string(r.name) + ": " + std::string(r.combos) + " combos, EV " +
           std::string(r.ev) + ", equity " + std::string(r.equity) + ", EQR " + std::string(r.eqr);
      ok = ok && !r.ev.empty() && !r.equity.empty();
    }
    record("e2e-node-values", ok,
           "NODE at " + A->browser().path() + " (board " + std::string(vb.get_node_board()) + ", pot " +
               std::string(vb.get_node_pot()) + "): " + s + "; " + std::string(vb.get_node_values_note()));
    // Back to the root, then File ▸ Save Solution… (the sheet, Standard).
    A->window()->invoke_focus_browser();
    shortcut(A, "nav.root");
    return true;
  });
  add("e2e-save-sheet", [this] {
    if (!node(A) || A->browser().path() != "-") return false;
    events.clear();
    shortcut(A, "file.save_solution");
    return true;
  });
  add("e2e-save-click", [this] {
    auto& g = A->window()->global<BrowserNav>();
    if (!g.get_save_open() || waited < 1) return false;
    if (g.get_save_mode() != 0) record("e2e-save", false, "the sheet does not propose Standard");
    scripted->answers.push_back(docs / stem);
    auto& w = *A->window();
    click(win(A), w.get_save_sheet_save_x(), w.get_save_sheet_save_y());
    save_clicked = std::chrono::steady_clock::now();
    return true;
  });
  add("e2e-saved", [this] {
    const fs::path f = docs / (stem + ".isol");
    std::error_code ec;
    if (A->saving_solution() || !fs::exists(f, ec)) return false;
    save_wall_s = since(save_clicked);
    record("e2e-save", saw("save-sheet:save"),
           "⌥⌘S -> Save Solution sheet (Standard) -> Save… -> " + f.filename().string() + " (" +
               std::to_string(fs::file_size(f, ec)) + " bytes, " + fmt(save_wall_s, 2) + " s)");
    // L2: the node id's Copy Link to Node now names the saved solution and its file.
    {
      const std::string before(A->window()->invoke_paste_from_clipboard());
      A->command("browser.copy_node_link");
      saved_link = std::string(A->window()->invoke_paste_from_clipboard());
      A->window()->invoke_copy_to_clipboard(slint::SharedString(before));
      const std::string sol = A->workspace() ? A->workspace()->solution_id() : std::string();
      record("e2e-node-link",
             !sol.empty() && saved_link == gs::app::node_link(sol, f.filename().string(), "-") &&
                 saved_link.find("&file=" + f.filename().string()) != std::string::npos,
             "after the save, Copy Link to Node at the root -> '" + saved_link + "'");
    }
    docs_before = app.documents().size();
    scripted->answers.push_back(f);
    A->window()->invoke_focus_browser();
    shortcut(A, "file.open");
    open_clicked = std::chrono::steady_clock::now();
    return true;
  }, spot_mode ? kSpotFileTicks : 300);
  add("e2e-reopen", [this] {
    const auto all = app.documents();
    if (all.size() <= docs_before) return false;
    D = all.back();
    auto* ws = D->workspace();
    if (!ws || ws->loader().busy() || !D->has_source()) return false;
    const auto* n = node(D);
    if (!n || n->seat_ev.size() != 2 || waited < 2) return false;
    reopened_ev = n->seat_ev;
    reopen_wall_s = since(open_clicked);
    const double d = root_ev.size() == 2 ? std::max(std::abs(reopened_ev[0] - root_ev[0]), std::abs(reopened_ev[1] - root_ev[1])) : 1e9;
    record("e2e-reopen",
           D->browse_mode() && D->tab() == gs::app::Tab::kBrowser && !ws->can("tree.build") && d < 1e-3,
           "File ▸ Open… " + stem + ".isol -> browse-mode window after " + fmt(reopen_wall_s, 2) + " s at " + D->browser().path() + ": root EV OOP " +
               fmt(reopened_ev[0]) + ", IP " + fmt(reopened_ev[1]) + " (live solve: " +
               (root_ev.size() == 2 ? fmt(root_ev[0]) + ", " + fmt(root_ev[1]) : "-") + "; max diff " + fmt(d, 6) + ")");
    shot(D, "e2e_reopened.png");
    {
      const std::string before(D->window()->invoke_paste_from_clipboard());
      D->command("browser.copy_node_link");
      const std::string link(D->window()->invoke_paste_from_clipboard());
      D->window()->invoke_copy_to_clipboard(slint::SharedString(before));
      record(
          "e2e-node-link-reopened", !saved_link.empty() && link == saved_link,
          "the reopened .isol (browse mode) at the root: Copy Link to Node -> the same link '" + link + "'");
    }
    // U11: read-only Node Locking on reopened .isol.
    {
      D->command("analysis.node_locking");
      auto* nl = D->node_lock();
      const bool ro = nl && nl->is_open() && nl->window() && nl->window()->get_read_only() &&
                      !nl->window()->get_can_save();
      if (nl) nl->close();
      record("e2e-u11-readonly", ro, "reopened .isol: Node Locking opens in read-only mode with Save disabled");
    }
    return true;
  }, spot_mode ? kSpotFileTicks : 300);
  // U15 real-engine end-to-end check on the reopened solved solution D (before U5 closes D): EQR, Compare,
  // Strategy+React, Real frequency, Size grouping, Copy Node Table, and NodeCache hit.
  add("e2e-u15-eqr", [this] {
    if (spot_mode || !D || !alive(D)) return true;
    if (waited == 0) {
      D->command("nav.root");
      D->command("view.mode.eqr");
      return false;
    }
    if (D->browser().loading() || !D->browser().snapshot() || waited < 2) return false;
    const auto* eqr_s = D->browser().snapshot();
    bool eqr_ok = D->browser().view().mode == gs::app::ViewMode::kEqr && eqr_s != nullptr;
    if (eqr_ok) {
      bool any = false;
      for (const auto& c : eqr_s->grid.cells)
        if (c.state == gs::app::CellState::kInRange && !c.corner.empty()) any = true;
      eqr_ok = any;
    }
    D->command("view.freq.real");
    const bool real_ok = D->workspace()->is_on("view.freq.real") &&
                         !D->browser().snapshot()->grid.actions.empty() &&
                         D->browser().snapshot()->grid.actions[0].freq_real.has_value();
    D->command("view.freq.combo");
    const std::string tsv = D->views().node_table_tsv();
    const bool tsv_ok = tsv.starts_with("hand\tcombos\tweight\t");
    D->command("view.data:compare");  // may trigger async kActionEv query
    record("e2e-u15-views", eqr_ok && real_ok && tsv_ok,
           app.options().engine_id + ": EQR=" + std::to_string(eqr_ok) +
               " RealFreq=" + std::to_string(real_ok) + " NodeTableTSV=" + std::to_string(tsv.size()) + "B");
    return true;
  }, 40);
  add("e2e-u15-compare", [this] {
    if (spot_mode || !D || !alive(D)) return true;
    if (D->browser().loading() || !D->browser().snapshot() || waited < 2) return false;
    const auto* cmp_s = D->browser().snapshot();
    const bool cmp_ok = D->browser().view().mode == gs::app::ViewMode::kCompareEv && cmp_s &&
                        cmp_s->grid.compare_a >= 0 && cmp_s->grid.compare_b >= 0 &&
                        cmp_s->grid.compare_a != cmp_s->grid.compare_b;
    D->command("view.data:strategy_react");
    record("e2e-u15-compare", cmp_ok,
           app.options().engine_id + ": Compare A=" + std::to_string(cmp_s ? cmp_s->grid.compare_a : -1) +
               " B=" + std::to_string(cmp_s ? cmp_s->grid.compare_b : -1));
    return true;
  }, 40);
  add("e2e-u15-strategy-react", [this] {
    if (spot_mode || !D || !alive(D)) return true;
    if (D->browser().loading() || !D->browser().snapshot() || waited < 2) return false;
    const auto* s = D->browser().snapshot();
    const bool sr_ok = s && s->has_react && s->react && !s->react->empty();
    D->command("view.mode.strategy");
    record("e2e-u15-strategy-react", sr_ok,
           app.options().engine_id + ": Strategy+React populated on solved solution");
    return true;
  }, 40);
  // ---- U5: Save Full -> reopen -> Continue Solving -> Go (both stub e2e and real engine e2e) -----------
  add("e2e-save-full-sheet", [this] {
    if (D && alive(D)) {
      D->close_now();
      D = nullptr;
    }
    A->window()->show();
    A->window()->invoke_focus_browser();
    events.clear();
    shortcut(A, "file.save_solution");
    return true;
  });
  add("e2e-save-full-click", [this] {
    auto& g = A->window()->global<BrowserNav>();
    if (!g.get_save_open() || waited < 2) return false;
    auto& w = *A->window();
    // Pick Full mode (second radio row).
    const float mx = w.get_save_sheet_modes_x();
    const float my = w.get_save_sheet_modes_y() + w.get_save_sheet_modes_height() * 0.75f;
    click(win(A), mx, my);
    return true;
  });
  add("e2e-save-full-accept", [this] {
    auto& g = A->window()->global<BrowserNav>();
    if (!g.get_save_open() || g.get_save_mode() != 1 || waited < 1) return false;
    scripted->answers.push_back(docs / (stem + "_full"));
    auto& w = *A->window();
    click(win(A), w.get_save_sheet_save_x(), w.get_save_sheet_save_y());
    save_clicked = std::chrono::steady_clock::now();
    return true;
  });
  add("e2e-saved-full", [this] {
    const fs::path f = docs / (stem + "_full.isol");
    std::error_code ec;
    if (A->saving_solution() || !fs::exists(f, ec)) return false;
    full_save_wall_s = since(save_clicked);
    const auto probe = gs::api::probe_solution(f.string());
    record("e2e-save-full", probe.status.ok() && probe.save_mode == "full" && probe.resumable,
           "⌥⌘S -> Save Solution sheet (Full) -> Save… -> " + f.filename().string() + " (" +
               std::to_string(fs::file_size(f, ec)) + " bytes, " + fmt(full_save_wall_s, 2) +
               " s, save_mode=" + probe.save_mode + ")");
    docs_before = app.documents().size();
    scripted->answers.push_back(f);
    A->window()->invoke_focus_browser();
    shortcut(A, "file.open");
    return true;
  }, spot_mode ? kSpotFileTicks : 300);
  add("e2e-reopen-full", [this] {
    const auto all = app.documents();
    if (all.size() <= docs_before) return false;
    F = all.back();
    auto* ws = F->workspace();
    if (!ws || ws->loader().busy() || !F->has_source()) return false;
    const auto* n = node(F);
    if (!n || n->seat_ev.size() != 2 || waited < 2) return false;
    auto& g = F->window()->global<BrowserNav>();
    const double d = root_ev.size() == 2
                         ? std::max(std::abs(n->seat_ev[0] - root_ev[0]), std::abs(n->seat_ev[1] - root_ev[1]))
                         : 1e9;
    record("e2e-reopen-full",
           F->browse_mode() && ws->can_continue_solution() && g.get_browse_resumable() && d < 1e-3,
           "reopened Full .isol (browse-only, resumable=" + std::to_string(g.get_browse_resumable()) +
               ", root EV max diff " + fmt(d, 6) + ")");
    shot(F, "e2e_reopened_full.png");
    auto& w = *F->window();
    click(win(F), w.get_browse_continue_x(), w.get_browse_continue_y());
    return true;
  }, spot_mode ? kSpotFileTicks : 300);
  add("e2e-continue-ready", [this] {
    if (!F || !alive(F) || !F->workspace()) return true;
    if (F->browse_mode() || F->job().state() != gs::api::JobState::kReady) return false;
    continued_from_iteration = F->job().progress().iteration;
    F->workspace()->document().update("Continue Cap", [&](gs::app::SpotDocument& d) {
      gs::api::Targets t;
      t.target_metric = 0;
      t.max_iterations = continued_from_iteration + 12;
      d.targets = t;
    });
    F->command("solver.go");
    return true;
  }, spot_mode ? kSpotFileTicks : 400);
  add("e2e-continue-done", [this] {
    if (!F || !alive(F) || !F->workspace()) return true;
    if (F->job().state() != gs::api::JobState::kFinished && F->job().state() != gs::api::JobState::kStopped)
      return false;
    const auto* n = node(F);
    if (!n || n->seat_ev.size() != 2) return false;
    continued_to_iteration = F->job().progress().iteration;
    const bool finite_ev = std::isfinite(n->seat_ev[0]) && std::isfinite(n->seat_ev[1]);
    record("e2e-continue-solving",
           continued_from_iteration == iterations && continued_to_iteration > continued_from_iteration && finite_ev,
           "Continue Solving from Full save: restored at it " + std::to_string(continued_from_iteration) +
               " -> finished at it " + std::to_string(continued_to_iteration) + " (" + F->job().progress().backend +
               "), root EV OOP " + fmt(n->seat_ev[0]) + ", IP " + fmt(n->seat_ev[1]));
    shot(F, "e2e_continued.png");
    F->close_now();
    F = nullptr;
    return true;
  }, spot_mode ? kSpotFileTicks : 400);
  // U11: node lock -> re-solve with target_seat -> verify lock holds + Compare Nodes before/after +
  // real-engine board-symmetry conflict (apply_to_class disabled) & Rebuild Without Isomorphism.
  add("e2e-u11-lock-apply", [this] {
    if (spot_mode) return true;
    A->command("view.tab.browser");
    A->browser().go_to("-");
    return true;
  }, 20);
  add("e2e-u11-lock-trigger", [this] {
    if (spot_mode) return true;
    const auto* n = node(A);
    if (!n || n->header.path != "-") return false;
    A->command("analysis.node_locking");
    auto* nl = A->node_lock();
    if (!nl || !nl->is_open() || !nl->window()) {
      record("e2e-u11-node-lock", false, "Node Locking failed to open on live solve");
      return true;
    }
    auto* w = nl->window();
    w->invoke_action(slint::SharedString("select_all"));
    w->invoke_action_set_full(0);  // lock root 100% to display action 0
    w->invoke_action(slint::SharedString("lock_selected"));
    nl->trigger_save();
    return true;
  }, 40);
  add("e2e-u11-lock-and-go", [this] {
    if (spot_mode) return true;
    auto* nl = A->node_lock();
    if (nl && nl->busy()) return false;
    const bool locked = (!nl || !nl->is_open()) && !A->workspace()->locks_doc().locks.empty();
    // Set Stop on seat 1 gain (Targets::target_seat = 1) and run a short re-solve.
    A->window()->global<TreeState>().invoke_choice_set(slint::SharedString("calc.stop_on"), 2);
    A->command("solver.go");
    record("e2e-u11-node-lock", locked && A->workspace()->go_targets().target_seat == 1,
           app.options().engine_id + ": locked root strategy via Node Locking, set target_seat=1, resumed Go");
    return true;
  }, 40);
  add("e2e-u11-verify-compare", [this] {
    if (spot_mode) return true;
    const auto st = A->job().state();
    if (st == JobState::kRunning && waited < 10) return false;
    if (st == JobState::kRunning) {
      A->command("solver.stop");
      return false;
    }
    if (st == JobState::kStopping) return false;
    A->command("analysis.compare_nodes");
    auto* cmp = A->compare_nodes();
    const bool cmp_ok = cmp && cmp->is_open() && cmp->model().valid() &&
                        !cmp->model().seat_deltas().empty() && !cmp->model().action_deltas().empty();
    if (cmp) cmp->close();
    const bool still_locked = !A->workspace()->locks_doc().locks.empty();
    record("e2e-u11-compare", cmp_ok && still_locked,
           app.options().engine_id +
               ": lock persists after re-solve, Compare Nodes opens with before/after seat & action deltas");
    return true;
  }, 80);
  // Real-engine board-symmetry conflict (apply_to_class disabled) + Rebuild Without Isomorphism (m7).
  add("e2e-u11-board-sym-trigger", [this] {
    if (spot_mode || app.options().engine_id != "hu_postflop") return true;
    if (A->browser().loading() || !A->browser().snapshot()) return false;
    A->workspace()->clear_locks();
    A->command("analysis.node_locking");
    auto* nl = A->node_lock();
    if (!nl || !nl->is_open() || !nl->window()) {
      record("e2e-u11-board-sym-conflict", false, "Node Locking failed to open for board-symmetry check");
      return true;
    }
    auto* w = nl->window();
    // On two-tone QsJh2h, clubs (0) and diamonds (1) are interchangeable. Locking only AcKs (not AdKs) breaks
    // board symmetry -> check_locks reports an unresolvable conflict where apply_to_class is disabled.
    const int ac = gs::app::make_card(12, 0);  // Ac
    const int ks = gs::app::make_card(11, 3);  // Ks
    const int acks = gs::app::combo_index(ac, ks);
    w->invoke_action(slint::SharedString("clear_selection"));
    w->invoke_tile_clicked(acks);
    w->invoke_action_set_full(0);
    w->invoke_action(slint::SharedString("lock_selected"));
    nl->trigger_save();
    return true;
  }, 40);
  add("e2e-u11-board-sym-rebuild", [this] {
    if (spot_mode || app.options().engine_id != "hu_postflop") return true;
    auto* nl = A->node_lock();
    if (!nl || !nl->is_open()) return true;
    if (nl->busy()) return false;
    const bool sym_conflict = nl->conflict_open() && !nl->conflict_can_apply_class() && nl->conflict_can_rebuild();
    if (sym_conflict) {
      nl->trigger_conflict_rebuild();
    } else {
      record("e2e-u11-board-sym-conflict", false,
             "expected board-symmetry conflict with apply_to_class disabled (conflict_open=" +
                 std::to_string(nl->conflict_open()) + ", can_apply_class=" +
                 std::to_string(nl->conflict_can_apply_class()) + ", can_rebuild=" +
                 std::to_string(nl->conflict_can_rebuild()) + ")");
      nl->close();
    }
    return true;
  }, 40);
  add("e2e-u11-board-sym-verify", [this] {
    if (spot_mode || app.options().engine_id != "hu_postflop") return true;
    // If an unsaved-solve confirmation opened before rebuilding, discard & rebuild.
    if (app.confirm_open() && !A->workspace()->reapply_offer()) {
      app.answer_confirm(DialogChoice::kDestructive);
      return false;
    }
    auto* ws = A->workspace();
    if (!ws || ws->job().state() == JobState::kBuilding) return false;
    if (ws->locks_doc().locks.empty() && waited < 20) return false;
    const bool applied = !ws->locks_doc().locks.empty();
    record("e2e-u11-board-sym-conflict", applied,
           app.options().engine_id +
               ": board-symmetry conflict disabled apply_to_class, Rebuild Without Isomorphism auto-reapplied lock");
    return true;
  }, 120);
  add("e2e-report", [this] {
    nlohmann::json per_target = nlohmann::json::array();
    for (const auto& t : runs)
      per_target.push_back({{"target_pct", t.target},
                            {"iterations", t.iterations},
                            {"exploitability_pct", t.exploitability_pct},
                            {"engine_s", t.engine_s},
                            {"wall_s", t.wall_s},
                            {"ms_per_iteration", t.ms_per_iteration},
                            {"stop_reason", t.stop_reason}});
    nlohmann::json r = {{"spot", (docs / (stem + ".ispot")).string()},
                        {"isol", (docs / (stem + ".isol")).string()},
                        {"isol_full", (docs / (stem + "_full.isol")).string()},
                        {"engine", app.options().engine_id},
                        {"targets", per_target},
                        {"build_wall_s", build_wall_s},
                        {"save_wall_s", save_wall_s},
                        {"full_save_wall_s", full_save_wall_s},
                        {"reopen_wall_s", reopen_wall_s},
                        {"continued_from_iteration", continued_from_iteration},
                        {"continued_to_iteration", continued_to_iteration},
                        {"estimate", estimate_rows},
                        {"backend", backend},
                        {"iterations", iterations},
                        {"exploitability_pct", exploitability_pct},
                        {"stop_reason", stop_reason},
                        {"target_pct", targets.back()},
                        {"root_ev", root_ev},
                        {"reopened_root_ev", reopened_ev},
                        {"oop_range", spot_mode ? "" : kOopRange},
                        {"ip_range", spot_mode ? "" : kIpRange}};
    std::ofstream(fs::path(dir) / "e2e_result.json") << r.dump(2) << "\n";
    info("e2e-result", "e2e_result.json written");
    if (D && alive(D)) D->close_now();
    if (F && alive(F)) F->close_now();
    return true;
  });
}

}  // namespace

static nlohmann::json given_spotdoc(const E2EOptions& o) {
  std::ifstream in(o.spot);
  if (!in) throw std::runtime_error("e2e: cannot read " + o.spot.string());
  nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
  if (!j.is_object()) throw std::runtime_error("e2e: " + o.spot.string() + " is not JSON");
  if (j.value("schema", std::string()) == "gs.spot/2")
    j = {{"schema", "gs.spotdoc/2"}, {"name", o.spot.stem().string()}, {"spot", j}};
  if (j.value("schema", std::string()) != "gs.spotdoc/2" || !j.contains("spot"))
    throw std::runtime_error("e2e: " + o.spot.string() + " is neither gs.spotdoc/2 nor gs.spot/2");
  const uint32_t max_it = j.contains("targets") ? j["targets"].value("max_iterations", 5000u) : 5000u;
  j["targets"] = {{"target_metric", spot_targets(o).front()}, {"max_iterations", max_it}, {"max_seconds", 0}};
  j["solutions"] = nlohmann::json::array();
  j["ui"] = {{"last_path", "-"}, {"view", "tab=tree&mode=strategy&grid=actor&units=chips"}};
  return j;
}

fs::path prepare_e2e(const std::string& dir, const E2EOptions& opts) {
  const fs::path d(dir);
  std::error_code ec;
  for (const char* sub : {"config", "docs", "library"}) fs::remove_all(d / sub, ec);
  fs::create_directories(d / "docs");
  fs::create_directories(d / "config");
  const fs::path f = d / "docs" / (spot_stem(opts) + ".ispot");
  const nlohmann::json doc = opts.spot.empty() ? e2e_spotdoc() : given_spotdoc(opts);
  if (!gs::app::write_file_atomic(f, doc.dump(2) + "\n"))
    throw std::runtime_error("e2e: cannot write " + f.string());
  return f;
}

std::shared_ptr<int> run_e2e(App& app, const std::string& dir, const E2EOptions& opts) {
  auto g = std::make_shared<E2E>(app, dir, opts);
  auto result = std::make_shared<int>(-1);
  auto sd = std::make_unique<ScriptedDialogs>();
  g->scripted = sd.get();
  app.set_dialogs(std::move(sd));
  app.on_event = [g](const std::string& e) { g->events.push_back(e); };
  app.model().registry().set_budget_bytes(0);  // no automatic parking on a small machine (as the gate)
  app.start();
  if (app.documents().empty()) {
    std::fprintf(stderr, "isolver-gui: e2e: the spot did not open\n");
    return result;
  }
  g->A = app.documents().front();
  auto rendered = g->rendered;
  g->notifier = !g->win(g->A).set_rendering_notifier([rendered](slint::RenderingState s, slint::GraphicsAPI) {
    if (s == slint::RenderingState::AfterRendering) *rendered = true;
  });
  g->build_steps();
  if (g->spot_mode) {
    std::string t;
    for (double x : g->targets) t += (t.empty() ? "" : ", ") + fmt(x, 2) + "%";
    g->info("e2e-spot", "engine " + app.options().engine_id + "; spot " + opts.spot.string() + "; targets " + t);
  } else {
    g->info("e2e-spot", "engine " + app.options().engine_id + "; OOP " + kOopRange + "; IP " + kIpRange);
  }
  g->timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(kTickMs), [g, result] {
    if (g->tick()) return;
    g->timer.stop();
    char buf[100];
    std::snprintf(buf, sizeof buf, "%d failure(s)", g->failures);
    g->info("summary", buf);
    if (!g->app.options().report.empty()) {
      std::ofstream out(g->app.options().report, std::ios::app);
      for (const auto& l : g->lines) out << l << "\n";
    }
    *result = g->failures;
    g->app.on_event = nullptr;
    g->app.quit_now(0);  // the solve is saved; nothing to ask
  });
  return result;
}

}  // namespace isolver
