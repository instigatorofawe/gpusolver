#include "gate_perf.hpp"

#include <algorithm>
#include <cctype>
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
#include "document.hpp"
#include "file_dialog.hpp"
#include "frame_probe.hpp"
#include "shell_catalog.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace fs = std::filesystem;
namespace kc = slint::platform::key_codes;
using gs::api::JobState;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int kTickMs = 20;
constexpr int kBuild = tree_slot::kBuild, kGo = tree_slot::kGo;  // tree tab controls (tree_tab.hpp)
constexpr double kNavPeriodS = 1.0;           // one navigation per second while solving (gui.md §3.6 G-QoS)
constexpr double kPausedPeriodS = 0.25;       // paused: one every 250 ms
constexpr double kNavTimeoutS = 3.0;          // a navigation not shown by then is a failure
constexpr double kFrameWaitS = 0.25;          // after the answer: the first frame drawn (else: none)
constexpr int kBurstPresses = 10;
constexpr int kBurstGapMs = 30;               // a fast key repeat

double ms_between(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}
double since_s(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

std::string fmt(double v, int decimals = 1) {
  char b[64];
  std::snprintf(b, sizeof b, "%.*f", decimals, v);
  return b;
}

slint::SharedString u8(std::u8string_view s) { return slint::SharedString(s); }

std::string key_text(std::string_view k) {
  auto s = [](std::u8string_view v) { return std::string(reinterpret_cast<const char*>(v.data()), v.size()); };
  if (k.size() == 6 && k.starts_with("Digit")) return std::string(k.substr(5));
  if (k == "UpArrow") return s(kc::UpArrow);
  if (k == "DownArrow") return s(kc::DownArrow);
  if (k == "LeftArrow") return s(kc::LeftArrow);
  if (k == "RightArrow") return s(kc::RightArrow);
  if (k == "Backspace") return s(kc::Backspace);
  if (k == "OpenBracket") return "[";
  if (k == "CloseBracket") return "]";
  if (k == "Period") return ".";
  std::string r(k);
  if (r.size() == 1) r[0] = char(std::tolower(static_cast<unsigned char>(r[0])));
  return r;
}

void press(slint::Window& w, const std::string& k) {
  w.dispatch_key_press_event(slint::SharedString(k));
  w.dispatch_key_release_event(slint::SharedString(k));
}

void chord(slint::Window& w, const gs::app::Shortcut& s) {
  std::vector<slint::SharedString> mods;
  if (s.primary) mods.push_back(u8(kc::Control));  // Slint's Control is ⌘ on macOS
  if (s.control) mods.push_back(u8(kc::Meta));
  if (s.alt) mods.push_back(u8(kc::Alt));
  if (s.shift) mods.push_back(u8(kc::Shift));
  for (const auto& m : mods) w.dispatch_key_press_event(m);
  press(w, key_text(s.key));
  for (auto it = mods.rbegin(); it != mods.rend(); ++it) w.dispatch_key_release_event(*it);
}

struct Pct {
  size_t n = 0;
  double p50 = 0, p95 = 0, max = 0;
};
Pct pct(std::vector<double> v) {
  Pct p;
  p.n = v.size();
  if (v.empty()) return p;
  std::sort(v.begin(), v.end());
  auto at = [&](double q) { return v[std::min(v.size() - 1, size_t(std::floor(q * double(v.size() - 1) + 0.5)))]; };
  p.p50 = at(0.5);
  p.p95 = at(0.95);
  p.max = v.back();
  return p;
}
nlohmann::json to_json(const Pct& p) { return {{"n", p.n}, {"p50", p.p50}, {"p95", p.p95}, {"max", p.max}}; }
nlohmann::json to_json(const FrameProbe::Pct& p) {
  return {{"n", p.n}, {"p50", p.p50}, {"p95", p.p95}, {"p99", p.p99}, {"max", p.max}};
}

struct Perf {
  Perf(App& a, std::string d, PerfOptions o) : app(a), dir(std::move(d)), opts(std::move(o)) {}
  App& app;
  std::string dir;
  PerfOptions opts;
  std::vector<std::string> lines;
  int failures = 0;
  slint::Timer timer, hover_timer, burst_timer;
  Document* A = nullptr;
  std::shared_ptr<bool> rendered = std::make_shared<bool>(false);
  bool notifier = false;
  Clock::time_point started = Clock::now(), build_clicked, running_since, window_start;
  bool running_seen = false, stop_sent = false;
  double build_wall_s = 0;
  std::string estimate_rows;

  // Steps (one per tick until it returns true).
  struct Step {
    std::string name;
    std::function<bool()> run;
    double max_s;
  };
  std::vector<Step> steps;
  size_t step = 0;
  Clock::time_point step_since = Clock::now();

  // ---- Navigation latency
  struct Nav {
    std::string how, from, to;
    bool running = false;
    double apply_ms = -1, frame_ms = -1;  // key press -> answer applied; -> first frame drawn after it
  };
  struct Pending {
    bool active = false, applied = false;
    Nav nav;
    Clock::time_point t0, t_apply;
  } pending;
  std::vector<Nav> navs;
  int cycle = 0;
  Clock::time_point next_nav;
  std::string turn_path;  // a turn decision node below the first two checks

  // ---- Bursts
  struct Burst {
    bool running = false;
    std::string from, to, how;
    double settle_apply_ms = -1, settle_frame_ms = -1;  // after the last press
    int presses = 0;
  };
  std::vector<Burst> bursts;
  int burst_left = 0, burst_dir = -1;  // -1: ⌘↓, +1: ⌘↑
  bool burst_active = false;
  Clock::time_point burst_last;

  // ---- View-mode switches while solving (command -> applied, command -> first frame)
  struct ViewSwitch {
    std::string mode;
    uint32_t want = 0;
    double apply_ms = -1, frame_ms = -1;
  };
  struct PendingView {
    bool active = false, applied = false;
    ViewSwitch sw;
    Clock::time_point t0, t_apply;
  } pending_view;
  std::vector<ViewSwitch> view_switches;
  int view_switch_i = 0;
  Clock::time_point next_view_switch;

  // ---- Throughput over the window
  uint32_t it0 = 0, it1 = 0;
  double el0 = 0, el1 = 0, wall_s = 0;
  std::vector<double> ms_per_it;
  uint32_t last_it_seen = 0;
  // ---- Frames
  FrameProbe::Stats frames;
  int hover_cell = 0;
  int hover_moves = 0;

  void record(const std::string& feature, bool pass, const std::string& detail) {
    char buf[1600];
    std::snprintf(buf, sizeof buf, "GATE %-22s %s  %s", feature.c_str(), pass ? "PASS" : "FAIL", detail.c_str());
    lines.emplace_back(buf);
    failures += !pass;
    std::printf("%s\n", buf);
    std::fflush(stdout);
  }
  void info(const std::string& feature, const std::string& detail) {
    char buf[1600];
    std::snprintf(buf, sizeof buf, "GATE %-22s INFO  %s", feature.c_str(), detail.c_str());
    lines.emplace_back(buf);
    std::printf("%s\n", buf);
    std::fflush(stdout);
  }
  slint::Window& win() { return A->window()->window(); }
  bool alive() const {
    for (auto* x : app.documents())
      if (x == A) return true;
    return false;
  }
  // A control of the tree tab (TreeState.control-probes, tree_tab.hpp tree_slot).
  void click_probe(int slot) {
    const auto r = tree_probe_rect(A->window()->global<TreeState>(), slot);
    const slint::LogicalPosition p(slint::Point<float>{r.cx(), r.cy()});
    win().dispatch_pointer_move_event(p);
    win().dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
    win().dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  }
  void shortcut(std::string_view id) {
    if (auto c = find_shell_command(id)) chord(win(), c->shortcut);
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
    const float sc = win().scale_factor() > 0 ? win().scale_factor() : 1.0f;
    const float mid = float(win().size().height) / sc / 2;
    const slint::LogicalPosition p(slint::Point<float>{r.cx(), mid});
    win().dispatch_pointer_move_event(p);
    win().dispatch_pointer_scroll_event(p, 0, mid - r.cy());
    win().dispatch_pointer_exit_event();
    return false;
  }
  int reveal_ticks = 0;
  const gs::api::NodeView* node() const {
    const auto* s = A->browser().snapshot();
    return s && s->node().header.path == A->browser().path() && !A->browser().loading() ? &s->node() : nullptr;
  }
  bool solving() const { return A->job().state() == JobState::kRunning; }

  // One navigation of the cycle; returns false when it changed nothing (then the next one is tried).
  bool navigate_once(bool running) {
    const std::string from = A->browser().path();
    std::string how;
    A->window()->invoke_focus_browser();
    const auto t0 = Clock::now();
    switch (cycle++ % 6) {
      case 0:
        how = "key 1 (action)";
        press(win(), "1");
        break;
      case 1:
        how = "Backspace (up)";
        press(win(), key_text("Backspace"));
        break;
      case 2:
        how = "go to turn node";
        A->browser().go_to(turn_path);
        break;
      case 3:
        how = "⌘↓ (turn card)";
        shortcut("nav.rank_prev");
        break;
      case 4:
        how = "key 1 (action)";
        press(win(), "1");
        break;
      default:
        how = "⌥⌘↑ (root)";
        shortcut("nav.root");
        break;
    }
    const std::string to = A->browser().path();
    if (to == from) return false;
    pending = {};
    pending.active = true;
    pending.t0 = t0;
    pending.nav.how = how;
    pending.nav.from = from;
    pending.nav.to = to;
    pending.nav.running = running;
    return true;
  }
  // Pending navigation bookkeeping; true when it is complete (or failed).
  bool settle_pending() {
    if (!pending.active) return true;
    const auto now = Clock::now();
    if (pending.applied && (pending.nav.frame_ms >= 0 || ms_between(pending.t_apply, now) > kFrameWaitS * 1000)) {
      navs.push_back(pending.nav);
      pending.active = false;
      return true;
    }
    if (!pending.applied && ms_between(pending.t0, now) > kNavTimeoutS * 1000) {
      record("perf-navigation", false,
             pending.nav.how + " " + pending.nav.from + " -> " + pending.nav.to + ": not shown after " +
                 fmt(kNavTimeoutS, 1) + " s");
      pending.active = false;
      return true;
    }
    return false;
  }
  void on_applied(const gs::app::BrowserSnapshot& s) {
    const auto now = Clock::now();
    if (pending.active && !pending.applied && s.node().header.path == pending.nav.to) {
      pending.applied = true;
      pending.t_apply = now;
      pending.nav.apply_ms = ms_between(pending.t0, now);
    }
    if (pending_view.active && !pending_view.applied && (s.fields & pending_view.sw.want) == pending_view.sw.want) {
      pending_view.applied = true;
      pending_view.t_apply = now;
      pending_view.sw.apply_ms = ms_between(pending_view.t0, now);
    }
    if (burst_active && burst_left == 0 && !bursts.empty() && bursts.back().settle_apply_ms < 0 &&
        s.node().header.path == bursts.back().to)
      bursts.back().settle_apply_ms = ms_between(burst_last, now);
  }
  void on_frame() {
    *rendered = true;
    const auto now = Clock::now();
    if (pending.active && pending.applied && pending.nav.frame_ms < 0) pending.nav.frame_ms = ms_between(pending.t0, now);
    if (pending_view.active && pending_view.applied && pending_view.sw.frame_ms < 0)
      pending_view.sw.frame_ms = ms_between(pending_view.t0, now);
    if (burst_active && !bursts.empty() && bursts.back().settle_apply_ms >= 0 && bursts.back().settle_frame_ms < 0)
      bursts.back().settle_frame_ms = ms_between(burst_last, now);
  }

  // A burst: kBurstPresses × ⌘↓ (or ⌘↑) at the current turn node, kBurstGapMs apart.
  void start_burst(bool running) {
    Burst b;
    b.running = running;
    b.from = A->browser().path();
    b.how = std::to_string(kBurstPresses) + (burst_dir < 0 ? " × ⌘↓" : " × ⌘↑");
    bursts.push_back(b);
    burst_left = kBurstPresses;
    burst_active = true;
    A->window()->invoke_focus_browser();
    burst_timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(kBurstGapMs), [this] {
      if (burst_left <= 0) return;
      A->window()->invoke_focus_browser();
      shortcut(burst_dir < 0 ? "nav.rank_prev" : "nav.rank_next");
      ++bursts.back().presses;
      if (--burst_left == 0) {
        burst_last = Clock::now();
        bursts.back().to = A->browser().path();
        burst_timer.stop();
      }
    });
  }
  // True when the current burst has settled (or timed out).
  bool burst_done() {
    if (!burst_active) return true;
    if (burst_left > 0) return false;
    Burst& b = bursts.back();
    const double since_last = ms_between(burst_last, Clock::now());
    if (b.to == b.from) {
      record("perf-burst", false, b.how + " at " + b.from + " moved nothing");
      burst_active = false;
      return true;
    }
    if (b.settle_apply_ms >= 0 && (b.settle_frame_ms >= 0 || since_last > b.settle_apply_ms + kFrameWaitS * 1000)) {
      burst_active = false;
      burst_dir = -burst_dir;
      return true;
    }
    if (since_last > kNavTimeoutS * 1000) {
      record("perf-burst", false, b.how + " " + b.from + " -> " + b.to + ": not shown after " + fmt(kNavTimeoutS, 1) + " s");
      burst_active = false;
      return true;
    }
    return false;
  }

  void build_steps();
  void report();
};

void Perf::build_steps() {
  auto add = [&](std::string name, std::function<bool()> f, double max_s) {
    steps.push_back({std::move(name), std::move(f), max_s});
  };
  add("perf-window", [this] {
    if (notifier && !*rendered && since_s(step_since) < 9) return false;
    info("perf-window", *rendered ? "first frame after " + fmt(since_s(started) * 1000, 0) + " ms" : "no first frame seen");
    return true;
  }, 10);
  add("perf-estimate", [this] {
    auto* t = A->tree_tab();
    if (!t || since_s(step_since) < 0.3) return false;
    const auto& e = t->model().estimate();
    if (e.state != gs::app::EstimateView::State::kOk && e.state != gs::app::EstimateView::State::kWarning) return false;
    if (!reveal(kBuild)) return false;
    for (const auto& r : e.rows) estimate_rows += (estimate_rows.empty() ? "" : "; ") + r.label + " " + r.value;
    info("perf-estimate", "'" + e.headline + "': " + estimate_rows);
    click_probe(kBuild);
    build_clicked = Clock::now();
    return true;
  }, 120);
  add("perf-build", [this] {
    if (A->job().state() != JobState::kReady) return false;
    build_wall_s = since_s(build_clicked);
    info("perf-build", "Build Tree -> Ready after " + fmt(build_wall_s, 2) + " s (" + A->job().status_line() + ")");
    click_probe(kGo);
    return true;
  }, 600);
  add("perf-warm", [this] {
    const auto& p = A->job().progress();
    if (!solving()) return false;
    if (!running_seen) running_seen = true, running_since = Clock::now();
    if (!p.phase.empty() || p.iteration < 2 || since_s(running_since) < opts.warmup_s) return false;
    info("perf-solve", "Running: backend " + p.backend + ", " + std::to_string(p.threads) + " threads, profile " +
                           (p.perf == gs::api::Performance::kMax          ? "Max"
                            : p.perf == gs::api::Performance::kBackground ? "Background"
                                                                          : "Balanced (Default)") +
                           ", iteration " + std::to_string(p.iteration) + ", " + fmt(p.ms_per_iteration, 1) +
                           " ms/iteration");
    if (!(opts.idle && opts.tree_tab)) shortcut("view.tab.browser");
    return true;
  }, 600);
  add("perf-browser", [this] {
    if (opts.idle) {
      if (!opts.tree_tab) {
        const auto* n = node();
        if (A->tab() != gs::app::Tab::kBrowser || !n || A->browser().path() != "-") return false;
      }
      if (!notifier) record("perf-frames", false, "frame probe: the renderer reports no frames");
      // Idle solve: no frame-probe strip, no hover timer, no navigation. Only count natural redraws.
      A->probe().start();
      const auto& p = A->job().progress();
      it0 = last_it_seen = p.iteration;
      el0 = p.elapsed_s;
      window_start = Clock::now();
      info("perf-window-start", "measuring IDLE (" + std::string(opts.tree_tab ? "tree" : "browser") +
                                    " tab) for " + fmt(opts.window_s, 0) + " s from iteration " +
                                    std::to_string(it0));
      return true;
    }
    const auto* n = node();
    if (A->tab() != gs::app::Tab::kBrowser || !n || A->browser().path() != "-" || n->header.actions.empty()) return false;
    // A turn decision node: the first two checks (the e2e spots' root starts with Check), then a 9 or a 7.
    const auto board = A->browser().root_board();
    std::string card;
    for (int rank : {7, 5, 3})
      for (int suit = 0; suit < 4 && card.empty(); ++suit) {
        const int c = gs::app::make_card(rank, suit);
        if (std::find(board.begin(), board.end(), c) == board.end()) card = gs::app::card_name(c);
      }
    turn_path = "X/X/D" + card;
    // The window: frames, hover, one navigation per second.
    if (!notifier) record("perf-frames", false, "frame probe: the renderer reports no frames");
    A->window()->set_frame_probe(true);
    A->probe().start();
    hover_timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(16), [this] {
      auto& w = *A->window();
      const float gx = w.get_grid_x(), gy = w.get_grid_y(), gw = w.get_grid_width(), gh = w.get_grid_height();
      hover_cell = (hover_cell + 1) % 169;
      const float x = gx + (float(hover_cell % 13) + 0.5f) * gw / 13, y = gy + (float(hover_cell / 13) + 0.5f) * gh / 13;
      win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{x, y}));
      ++hover_moves;
    });
    const auto& p = A->job().progress();
    it0 = last_it_seen = p.iteration;
    el0 = p.elapsed_s;
    window_start = Clock::now();
    next_nav = window_start + std::chrono::milliseconds(500);
    info("perf-window-start", "measuring for " + fmt(opts.window_s, 0) + " s from iteration " + std::to_string(it0) +
                                  "; turn node " + turn_path);
    return true;
  }, 30);
  add("perf-running", [this] {
    const auto& p = A->job().progress();
    if (p.iteration != last_it_seen) {
      last_it_seen = p.iteration;
      if (p.ms_per_iteration > 0) ms_per_it.push_back(p.ms_per_iteration);
    }
    if (!settle_pending()) return false;
    if (since_s(window_start) >= opts.window_s) {
      hover_timer.stop();
      A->probe().stop();
      A->window()->set_frame_probe(false);
      frames = A->probe().stats();
      it1 = p.iteration;
      el1 = p.elapsed_s;
      wall_s = since_s(window_start);
      if (!solving()) record("perf-running", false, "the solve stopped during the window");
      return true;
    }
    if (!opts.idle && Clock::now() >= next_nav) {
      for (int tries = 0; tries < 6 && !navigate_once(true); ++tries) {
      }
      next_nav += std::chrono::milliseconds(int64_t(kNavPeriodS * 1000));
    }
    return false;
  }, 3600);
  // Bursts while solving: from a turn node, alternately ten ⌘↓ and ten ⌘↑.
  auto bursts_step = [this](bool running) {
    return [this, running] {
      if (!burst_done()) return false;
      int done = 0;
      for (const auto& b : bursts) done += b.running == running;
      if (done >= opts.bursts) return true;
      if (done == 0 && burst_dir < 0) {  // start at a high turn card: X/X/DK?
        const auto board = A->browser().root_board();
        std::string card;
        for (int suit = 0; suit < 4 && card.empty(); ++suit) {
          const int c = gs::app::make_card(11, suit);  // a king
          if (std::find(board.begin(), board.end(), c) == board.end()) card = gs::app::card_name(c);
        }
        const std::string start = "X/X/D" + card;
        if (A->browser().path() != start) {
          A->browser().go_to(start);
          return false;
        }
        if (!node()) return false;
      }
      if (!node()) return false;
      start_burst(running);
      return false;
    };
  };
  if (!opts.idle) {
    add("perf-burst-running", bursts_step(true), 120);
    add("perf-view-switch", [this] {
      const auto now = Clock::now();
      if (pending_view.active) {
        if (pending_view.applied &&
            (pending_view.sw.frame_ms >= 0 || ms_between(pending_view.t_apply, now) > kFrameWaitS * 1000)) {
          view_switches.push_back(pending_view.sw);
          pending_view.active = false;
          next_view_switch = now + std::chrono::milliseconds(350);
        } else if (!pending_view.applied && ms_between(pending_view.t0, now) > kNavTimeoutS * 1000) {
          record("perf-view-switch", false,
                 pending_view.sw.mode + ": not applied after " + fmt(kNavTimeoutS, 1) + " s");
          pending_view.active = false;
          next_view_switch = now + std::chrono::milliseconds(350);
        } else {
          return false;
        }
      }
      if (int(view_switches.size()) >= opts.view_switches) {
        A->command("view.mode.strategy");
        return true;
      }
      if (view_switch_i == 0 && !node()) return false;
      if (view_switch_i > 0 && now < next_view_switch) return false;
      const bool eq = (view_switch_i++ % 2) == 0;
      pending_view = {};
      pending_view.active = true;
      pending_view.sw.mode = eq ? "view.mode.equity" : "view.mode.strategy_ev";
      pending_view.sw.want = eq ? gs::api::kEquity : gs::api::kActionValues;
      pending_view.t0 = Clock::now();
      A->command(pending_view.sw.mode);
      return false;
    }, 120);
  }
  add("perf-stop", [this] {
    if (A->job().state() == JobState::kStopped || A->job().state() == JobState::kFinished) return true;
    if (A->job().state() == JobState::kRunning && !stop_sent) {
      stop_sent = true;
      shortcut("solver.stop");
    }
    return false;
  }, 600);
  if (!opts.idle) {
  add("perf-paused-root", [this] {
    if (A->browser().path() != "-") {
      A->browser().go_to("-");
      return false;
    }
    if (!node()) return false;
    cycle = 0;
    burst_dir = -1;
    next_nav = Clock::now() + std::chrono::milliseconds(300);
    info("perf-stopped", "Stopped at iteration " + std::to_string(A->job().progress().iteration) + "; paused navigation");
    return true;
  }, 60);
  add("perf-paused", [this] {
    if (!settle_pending()) return false;
    int paused = 0;
    for (const auto& n : navs) paused += !n.running;
    if (paused >= opts.paused_navigations) {
      burst_dir = -1;
      return true;
    }
    if (Clock::now() >= next_nav) {
      for (int tries = 0; tries < 6 && !navigate_once(false); ++tries) {
      }
      next_nav = Clock::now() + std::chrono::milliseconds(int64_t(kPausedPeriodS * 1000));
    }
    return false;
  }, 300);
  add("perf-burst-paused", bursts_step(false), 120);
  }
  add("perf-report", [this] {
    report();
    return true;
  }, 10);
}

void Perf::report() {
  auto summarize = [&](bool running, const char* name) {
    std::vector<double> apply, frame;
    std::vector<double> flop_f, turn_f;
    for (const auto& n : navs)
      if (n.running == running) {
        apply.push_back(n.apply_ms);
        const double e2e = n.frame_ms >= 0 ? n.frame_ms : n.apply_ms;
        frame.push_back(e2e);
        (n.to.find("/D") != std::string::npos ? turn_f : flop_f).push_back(e2e);
      }
    const Pct a = pct(apply), f = pct(frame), fl = pct(flop_f), tu = pct(turn_f);
    info(name, std::to_string(f.n) + " navigations: end to end (key -> first frame after the answer) p50 " +
                   fmt(f.p50) + " / p95 " + fmt(f.p95) + " / max " + fmt(f.max) + " ms; answer applied p50 " +
                   fmt(a.p50) + " / p95 " + fmt(a.p95) + " ms; flop nodes p95 " + fmt(fl.p95) + " ms (" +
                   std::to_string(fl.n) + "), turn nodes p95 " + fmt(tu.p95) + " ms (" + std::to_string(tu.n) + ")");
    return nlohmann::json{{"end_to_end_ms", to_json(f)}, {"applied_ms", to_json(a)}, {"flop_end_to_end_ms", to_json(fl)},
                          {"turn_end_to_end_ms", to_json(tu)}};
  };
  auto burst_json = [&](bool running, const char* name) {
    std::vector<double> settle;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& b : bursts)
      if (b.running == running) {
        const double s = b.settle_frame_ms >= 0 ? b.settle_frame_ms : b.settle_apply_ms;
        settle.push_back(s);
        arr.push_back({{"how", b.how}, {"from", b.from}, {"to", b.to}, {"presses", b.presses},
                       {"settle_applied_ms", b.settle_apply_ms}, {"settle_frame_ms", b.settle_frame_ms}});
      }
    const Pct s = pct(settle);
    info(name, std::to_string(s.n) + " bursts of " + std::to_string(kBurstPresses) + " presses " +
                   std::to_string(kBurstGapMs) + " ms apart: settled after the last press p50 " + fmt(s.p50) +
                   " / max " + fmt(s.max) + " ms");
    return nlohmann::json{{"settle_ms", to_json(s)}, {"bursts", arr}};
  };
  const auto& p = A->job().progress();
  const double ips_wall = wall_s > 0 ? double(it1 - it0) / wall_s : 0;
  const double ips_engine = el1 > el0 ? double(it1 - it0) / (el1 - el0) : 0;
  const Pct mpi = pct(ms_per_it);
  info("perf-frames", "while solving, " + fmt(frames.seconds, 1) + " s, " +
                          fmt(frames.seconds > 0 ? double(frames.render_ms.n) / frames.seconds : 0, 1) + " frames/s (" +
                          (frames.offscreen ? "OFFSCREEN" : "on screen") + ", " + frames.graphics_api +
                          "): frame interval p50 " + fmt(frames.interval_ms.p50, 2) + " / p95 " +
                          fmt(frames.interval_ms.p95, 2) + " / p99 " + fmt(frames.interval_ms.p99, 2) + " / max " +
                          fmt(frames.interval_ms.max, 2) + " ms; render CPU p50 " + fmt(frames.render_ms.p50, 2) +
                          " / p95 " + fmt(frames.render_ms.p95, 2) + " ms; " + std::to_string(hover_moves) +
                          " hover moves");
  if (!opts.idle && frames.interval_ms.n < 10) record("perf-frames", false, "fewer than 10 frames in the window");
  info("perf-throughput", std::to_string(it1 - it0) + " iterations in " + fmt(wall_s, 1) + " s: " + fmt(ips_wall, 3) +
                              " it/s (wall, with the exploitability checks and the queries), " + fmt(ips_engine, 3) +
                              " it/s (engine clock); engine ms/iteration p50 " + fmt(mpi.p50, 1));
  nlohmann::json nav_arr = nlohmann::json::array();
  for (const auto& n : navs)
    nav_arr.push_back({{"how", n.how}, {"from", n.from}, {"to", n.to}, {"running", n.running},
                       {"applied_ms", n.apply_ms}, {"frame_ms", n.frame_ms}});
  nlohmann::json view_arr = nlohmann::json::array();
  std::vector<double> vw_apply, vw_frame;
  for (const auto& sw : view_switches) {
    vw_apply.push_back(sw.apply_ms);
    const double e2e = sw.frame_ms >= 0 ? sw.frame_ms : sw.apply_ms;
    vw_frame.push_back(e2e);
    view_arr.push_back({{"mode", sw.mode}, {"applied_ms", sw.apply_ms}, {"frame_ms", sw.frame_ms}});
  }
  const Pct va = pct(vw_apply), vf = pct(vw_frame);
  if (!view_switches.empty()) {
    info("perf-view-switch", std::to_string(va.n) + " view-mode switches while solving: command -> applied p50 " +
                                 fmt(va.p50) + " / p95 " + fmt(va.p95) + " / max " + fmt(va.max) +
                                 " ms; end to end p50 " + fmt(vf.p50) + " / p95 " + fmt(vf.p95) + " ms");
  }
  nlohmann::json r = {
      {"spot", opts.spot.string()},
      {"idle", opts.idle},
      {"tab", opts.idle && opts.tree_tab ? "tree" : "browser"},
      {"backend", p.backend},
      {"threads", p.threads},
      {"profile", p.perf == gs::api::Performance::kMax          ? "max"
                  : p.perf == gs::api::Performance::kBackground ? "background"
                                                                : "balanced"},
      {"estimate", estimate_rows},
      {"build_wall_s", build_wall_s},
      {"window_s", wall_s},
      {"iterations", it1 - it0},
      {"it_per_s_wall", ips_wall},
      {"it_per_s_engine", ips_engine},
      {"ms_per_iteration_p50", mpi.p50},
      {"frames",
       {{"seconds", frames.seconds},
        {"offscreen", frames.offscreen},
        {"graphics_api", frames.graphics_api},
        {"interval_ms", to_json(frames.interval_ms)},
        {"render_ms", to_json(frames.render_ms)},
        {"grid_update_ms", to_json(frames.update_ms)}}},
      {"hover_moves", hover_moves},
      {"running", summarize(true, "perf-nav-running")},
      {"paused", summarize(false, "perf-nav-paused")},
      {"bursts_running", burst_json(true, "perf-burst-running")},
      {"bursts_paused", burst_json(false, "perf-burst-paused")},
      {"view_switches_running",
       {{"applied_ms", to_json(va)}, {"end_to_end_ms", to_json(vf)}, {"switches", view_arr}}},
      {"navigations", nav_arr},
      {"failures", failures}};
  std::ofstream(fs::path(dir) / "perf_result.json") << r.dump(2) << "\n";
  info("perf-result", "perf_result.json written");
}

}  // namespace

fs::path prepare_perf(const std::string& dir, const PerfOptions& opts) {
  const fs::path d(dir);
  std::error_code ec;
  for (const char* sub : {"config", "docs", "library"}) fs::remove_all(d / sub, ec);
  fs::create_directories(d / "docs");
  fs::create_directories(d / "config");
  fs::path src = opts.spot;
#ifdef GPUSOLVER_SOURCE_DIR
  if (src.empty()) src = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "S3_QsJh2h.ispot";
#endif
  std::ifstream in(src);
  if (!in) throw std::runtime_error("perf: cannot read " + src.string());
  nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
  if (!j.is_object()) throw std::runtime_error("perf: " + src.string() + " is not JSON");
  if (j.value("schema", std::string()) == "gs.spot/1")
    j = {{"schema", "gs.spotdoc/1"}, {"name", src.stem().string()}, {"spot", j}};
  if (j.value("schema", std::string()) != "gs.spotdoc/1" || !j.contains("spot"))
    throw std::runtime_error("perf: " + src.string() + " is neither gs.spotdoc/1 nor gs.spot/1");
  // No accuracy stop and no limits: the scenario stops the solve itself.
  j["targets"] = {{"target_metric", 0}, {"max_iterations", 0}, {"max_seconds", 0}};
  j["solutions"] = nlohmann::json::array();
  j["ui"] = {{"last_path", "-"}, {"view", "tab=tree&mode=strategy&grid=actor&units=chips"}};
  const fs::path f = d / "docs" / (src.stem().string() + ".ispot");
  if (!gs::app::write_file_atomic(f, j.dump(2) + "\n")) throw std::runtime_error("perf: cannot write " + f.string());
  return f;
}

std::shared_ptr<int> run_perf(App& app, const std::string& dir, const PerfOptions& opts) {
  auto g = std::make_shared<Perf>(app, dir, opts);
  auto result = std::make_shared<int>(-1);
  app.set_dialogs(std::make_unique<ScriptedDialogs>());
  app.start();
  if (app.documents().empty()) {
    std::fprintf(stderr, "isolver-gui: perf: the spot did not open\n");
    return result;
  }
  g->A = app.documents().front();
  // One rendering notifier per window: the document's frame probe, whose hook sees every frame.
  std::string why;
  g->notifier = g->A->probe().attach(g->win(), &why);
  g->A->probe().on_after_render = [w = std::weak_ptr<Perf>(g)] {
    if (auto p = w.lock()) p->on_frame();
  };
  g->A->on_snapshot_applied = [w = std::weak_ptr<Perf>(g)](const gs::app::BrowserSnapshot& s) {
    if (auto p = w.lock()) p->on_applied(s);
  };
  g->build_steps();
  g->info("perf-spot", "engine " + app.options().engine_id + "; spot " + opts.spot.string() + "; window " +
                           fmt(opts.window_s, 0) + " s");
  g->timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(kTickMs), [g, result] {
    bool more = true;
    if (!g->alive()) {
      g->record("perf", false, "the scenario's document is gone");
      more = false;
    } else if (g->step < g->steps.size()) {
      auto& s = g->steps[g->step];
      if (s.run()) {
        ++g->step;
        g->step_since = Clock::now();
      } else if (since_s(g->step_since) > s.max_s) {
        g->record(s.name, false, "timed out after " + fmt(s.max_s, 0) + " s");
        ++g->step;
        g->step_since = Clock::now();
      }
      more = g->step < g->steps.size();
    } else {
      more = false;
    }
    if (more) return;
    g->timer.stop();
    g->hover_timer.stop();
    g->burst_timer.stop();
    if (g->alive()) {
      g->A->on_snapshot_applied = nullptr;
      g->A->probe().on_after_render = nullptr;
    }
    char buf[100];
    std::snprintf(buf, sizeof buf, "%d failure(s)", g->failures);
    g->info("summary", buf);
    if (!g->app.options().report.empty()) {
      std::ofstream out(g->app.options().report, std::ios::app);
      for (const auto& l : g->lines) out << l << "\n";
    }
    *result = g->failures;
    g->app.quit_now(0);
  });
  return result;
}

}  // namespace isolver
