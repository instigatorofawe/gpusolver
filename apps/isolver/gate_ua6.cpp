// UA6: the gate's "stable layout while solving" checks (iSolver --gate; docs/design/ua6.md, unified_app.md §3.9).
// Two stub solves run long enough for their numbers to change in length (the iteration gains digits, the metric
// crosses a decade, the time ticks): a heads-up one (hu_postflop_stub, 8 ms an iteration) and a preflop one (the
// gate's preflop stub engine, a 6-max preset with a seat's gain as its stop metric, so the Node locks rows show).
// Each is watched on its setup tab (Run details open) and then on the Browser (a class picked, so the combo tiles
// show). On every tick the step samples the window rectangle of each live widget (LiveLayout.probes: the status
// bar's message, readout fields, sparkline and buttons; the tab's columns, state text, metric line, rows, sparkline
// and log) and of every control the other gate probes track (TreeState control and field probes, ViewsBridge
// probes), plus the combo tiles' line fits (which label form a line shows). Against the first sample, nothing may
// move, resize, appear or go while only the values change: after each sample the LiveLayout slots are emptied and
// every live probe reports again, so a probe that went away leaves its slot empty. The setup tab's phase also
// requires the Run details rows (the click opened the section), the Browser's that the clicked class is pinned.
// Then the solve stops, the setup is edited (the tree goes stale) and the state text, now its longest usual form
// ("Stopped: Go resumes; … The setup changed since the build: Rebuild to apply it."), must show whole at the
// default window size (1280 x 840, where it fits one line) and at the minimum (960 x 640), where the preflop
// tab's narrower column wraps it to two lines.
#include "gate_steps.hpp"

#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <string>

#include "app.hpp"
#include "app/file_io.hpp"
#include "app/preflop.hpp"
#include "app/spot_document.hpp"
#include "browser_views.hpp"
#include "document.hpp"
#include "live_layout.hpp"
#include "preflop_tab.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;

// How long each phase samples (ticks of the gate, 150 ms) and the tolerance of a "move" (logical px).
constexpr int kSampleTicks = 24;  // at least; then on until a field changed length (at most kMaxSampleTicks)
constexpr int kMaxSampleTicks = 80;
constexpr int kMinSamples = 10;
constexpr float kTolerance = 0.5f;

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();  // no hover left behind: a hover line or tooltip is not a value change
}

// Brings the window's element tree up to date before its probes are read. Slint instantiates the items of a
// newly shown `if` or `for` (the Run details rows, the Node locks rows, the estimate rows) lazily, when the window
// draws or takes an input event, and only then do their probes report and the layout around them settle. A
// window the system does not redraw (macOS: covered, or the display asleep) would otherwise keep stale probes:
// the Run details header's rectangle from before the rows above it showed (the click lands elsewhere), and no
// rows at all. An input event does the instantiation (and runs the pending change handlers, so the probes
// report) whether or not the window draws; a pointer exit changes nothing else.
void settle(slint::Window& w) { w.dispatch_pointer_exit_event(); }

struct Rect {
  float x = 0, y = 0, w = 0, h = 0;
};

// One phase's watch: the first sample is the reference; each later one is compared with it.
struct Watch {
  std::map<std::string, Rect> base;
  std::map<std::string, int> base_fits;
  int samples = 0;
  std::set<std::string> moved;  // "live:8 x 412->418" (the first change of each key)
  std::set<std::string> readouts, widths;  // widths: the fields' lengths "it/metric/time"
  std::string first_readout, last_readout;
  int clicked_at = -1;  // the Browser phase: the tick its class was clicked
  int picked = -1, pinned = -1;  // the Browser phase: the class clicked and the class pinned after it
  bool primed = false;  // the slots were emptied once before the reference sample (no stale rectangles)
  void reset() { *this = Watch{}; }
};

struct UA6 {
  GateHooks h;
  Document* hu = nullptr;
  Document* pf = nullptr;
  Watch watch;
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
  std::string verdict(const std::string& detail) const { return ok ? detail : "wrong: " + why + " (" + detail + ")"; }
  bool lost(const std::string& step, Document*& d) {
    if (alive(d)) return false;
    h.record(step, false, "the window is gone");
    d = nullptr;
    return true;
  }

  // Every probed rectangle of the window's visible tab and its status bar, by key.
  std::map<std::string, Rect> rects(Document& d) const {
    std::map<std::string, Rect> out;
    auto& w = *d.window();
    const auto& live = w.global<LiveLayout>();
    auto add_live = [&](int first, int last) {
      for (int s = first; s <= last; ++s)
        if (const auto r = live_probe(live, s); r.valid()) out["live:" + std::to_string(s)] = {r.x, r.y, r.w, r.h};
    };
    add_live(live_slot::kStatusFirst, live_slot::kStatusLast);
    const auto& ts = w.global<TreeState>();
    auto add_tree = [&](int first, int last, bool field) {
      for (int s = first; s < last; ++s)
        if (const auto r = tree_probe_rect(ts, s, field); r.x >= 0 && r.w > 0)
          out[(field ? "field:" : "tree:") + std::to_string(s)] = {r.x, r.y, r.w, r.h};
    };
    const bool preflop = d.workspace() && d.workspace()->preflop();
    if (d.tab() == gs::app::Tab::kTree) {
      if (preflop) {
        add_live(live_slot::kPfFirst, live_slot::kPfLast);
        add_tree(300, 390, false);  // pf_slot: the preflop tab's controls (390+ belong to the Browser's strip)
      } else {
        add_live(live_slot::kTreeFirst, live_slot::kTreeLast);
        add_tree(0, 300, false);  // tree_slot: the tab's controls
        add_tree(0, 64, true);    // its setup fields' boxes
      }
    } else {
      const auto& vb = w.global<ViewsBridge>();
      for (int s = 0; s < views_slot::kCount; ++s)
        if (const auto r = views_probe(vb, s); r.valid()) out["views:" + std::to_string(s)] = {r.x, r.y, r.w, r.h};
      if (preflop) add_tree(390, 500, false);  // the spot selector's strip and chips
    }
    return out;
  }
  std::map<std::string, int> fits(Document& d) const {
    std::map<std::string, int> out;
    if (d.tab() != gs::app::Tab::kBrowser) return out;
    const auto& vb = d.window()->global<ViewsBridge>();
    for (int t = 0; t < views_slot::kTileProbes; ++t)
      for (int k = 0; k < views_slot::kTileLineProbes; ++k)
        if (const int f = views_tile_fit(vb, t, k); f > 0) out[std::to_string(t) + ":" + std::to_string(k)] = f;
    return out;
  }
  std::string readout(Document& d) const {
    auto& w = *d.window();
    return std::string(w.get_readout_text());
  }
  // Compares a sample with the reference. The first call only empties the LiveLayout slots (each live probe
  // reports again before the next tick), so the reference holds no rectangle of an earlier tab or phase.
  void sample(Document& d) {
    const auto& live = d.window()->global<LiveLayout>();
    settle(d.window()->window());
    if (!watch.primed) {
      watch.primed = true;
      clear_live_probes(live);
      return;
    }
    const auto now = rects(d);
    const auto f = fits(d);
    const std::string r = readout(d);
    const auto fields = d.window()->get_readout_fields();
    std::string lengths;
    for (size_t i = 0; fields && i < 3 && i < fields->row_count(); ++i)
      lengths += std::to_string(std::string(*fields->row_data(i)).size()) + "/";
    if (watch.samples == 0) {
      watch.base = now;
      watch.base_fits = f;
      watch.first_readout = r;
    } else {
      auto note = [&](const std::string& key, const std::string& what) {
        for (const auto& m : watch.moved)
          if (m.rfind(key + " ", 0) == 0) return;
        watch.moved.insert(key + " " + what);
      };
      for (const auto& [key, b] : watch.base) {
        const auto it2 = now.find(key);
        if (it2 == now.end()) {
          note(key, "gone");
          continue;
        }
        const Rect& c = it2->second;
        if (std::fabs(c.x - b.x) > kTolerance || std::fabs(c.y - b.y) > kTolerance ||
            std::fabs(c.w - b.w) > kTolerance || std::fabs(c.h - b.h) > kTolerance) {
          char buf[160];
          std::snprintf(buf, sizeof buf, "(%.1f,%.1f %.1fx%.1f)->(%.1f,%.1f %.1fx%.1f)", b.x, b.y, b.w, b.h, c.x, c.y,
                        c.w, c.h);
          note(key, buf);
        }
      }
      for (const auto& [key, c] : now)
        if (!watch.base.count(key)) note(key, "appeared");
      for (const auto& [key, b] : watch.base_fits) {
        const auto it2 = f.find(key);
        if (it2 != f.end() && it2->second != b)
          note("fit:" + key, "line fit " + std::to_string(b) + "->" + std::to_string(it2->second));
      }
    }
    ++watch.samples;
    watch.readouts.insert(r);
    watch.last_readout = r;
    if (!lengths.empty()) watch.widths.insert(lengths);
    clear_live_probes(live);  // the next sample sees only the probes still there
  }
  // The phase's verdict: no change, enough samples, values that changed (in length too).
  // `need_rows`: the first Run details row's slot that must be in the reference (the section is open).
  void judge(const std::string& step, const std::string& what, bool tiles = false, int need_rows = -1) {
    start();
    if (need_rows >= 0)
      need(watch.base.count("live:" + std::to_string(need_rows)) > 0,
           "no Run details row in the window (the click did not open the section)");
    if (tiles)
      need(watch.picked >= 0 && watch.pinned == watch.picked,
           "the clicked class " + std::to_string(watch.picked) + " is not pinned (" + std::to_string(watch.pinned) +
               ")");
    need(watch.samples >= kMinSamples, std::to_string(watch.samples) + " samples while running (want " +
                                           std::to_string(kMinSamples) + ")");
    need(watch.readouts.size() >= 4, "the readout changed " + std::to_string(watch.readouts.size()) + " times");
    need(watch.widths.size() >= 2, "no field changed length (iteration, metric, time)");
    if (tiles) need(!watch.base_fits.empty(), "no combo tile lines to watch (the clicked class shows none)");
    std::string moved;
    int n = 0;
    for (const auto& m : watch.moved)
      if (n++ < 6) moved += (moved.empty() ? "" : "; ") + m;
    if (watch.moved.size() > 6) moved += "; …";
    need(watch.moved.empty(), std::to_string(watch.moved.size()) + " rectangle(s) moved: " + moved);
    h.record(step, ok,
             verdict(what + ": " + std::to_string(watch.base.size()) + " rectangles and " +
                     std::to_string(watch.base_fits.size()) + " tile lines steady over " +
                     std::to_string(watch.samples) + " samples; readout '" + watch.first_readout + "' .. '" +
                     watch.last_readout + "'"));
  }
};

bool running(Document& d) { return d.workspace() && d.job().state() == gs::api::JobState::kRunning; }

gs::app::SpotDocument hu_spot(const fs::path& docs) {
  auto text = gs::app::read_file(docs / "S3_QsJh2h.ispot");
  auto doc = text ? gs::app::SpotDocument::parse(*text) : std::nullopt;
  gs::app::SpotDocument d = doc ? *doc : gs::app::SpotDocument{};
  d.name = "UA6 steady layout";
  d.solutions.clear();
  d.last_path.clear();
  d.view.clear();
  gs::api::Targets t;
  t.target_metric = 0;  // no early stop: the time limit ends it
  t.max_iterations = 0;
  t.max_seconds = 40;
  d.targets = t;
  return d;
}

gs::app::SpotDocument preflop_spot() {
  gs::app::SpotDocument d = gs::app::preflop_document(gs::app::find_preflop_preset("6max_100bb")->setup);
  d.name = "UA6 steady layout (preflop)";
  gs::api::Targets t = d.targets.value_or(gs::api::Targets{});
  t.target_metric = 0;
  t.max_iterations = 0;
  t.max_seconds = 40;
  t.target_seat = 0;  // a seat's gain as the stop metric: the Node locks section shows (MC18)
  d.targets = t;
  return d;
}

// The steps of one window: open, build, Go; the setup tab watched; the Browser watched; Stop and close.
void add_window_steps(const std::shared_ptr<UA6>& u, const std::string& tag, bool preflop) {
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };
  auto doc = [u, preflop]() -> Document*& { return preflop ? u->pf : u->hu; };
  const std::string p = "ua6-" + tag;

  add(p + "-open", [u, p, preflop, doc] {
    Document*& d = doc();
    d = u->h.app->open_spot_document(preflop ? preflop_spot() : hu_spot(u->h.docs));
    if (!d || !d->workspace()) {
      u->h.record(p + "-open", false, "no window");
      d = nullptr;
      return true;
    }
    d->window()->window().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    if (d->tab() != gs::app::Tab::kTree) d->command("view.tab.tree");
    d->command("tree.build");
    return true;
  });
  add(p + "-build", [u, p, preflop, doc] {
    Document*& d = doc();
    if (!d) return true;
    if (u->lost(p + "-build", d)) return true;
    const auto st = d->job().state();
    if (st == gs::api::JobState::kFailed) {
      u->h.record(p + "-build", false, "build failed: " + d->job().progress().error.message);
      return true;
    }
    if (st != gs::api::JobState::kReady || u->h.waited() < 2) return false;
    // Run details open (its rows are live too), then Go.
    settle(d->window()->window());  // the header where it is now, below the build's estimate rows
    const auto& ts = d->window()->global<TreeState>();
    const auto r = tree_probe_rect(ts, preflop ? int(pf_slot::kRunDetails) : int(tree_slot::kRunDetails));
    if (r.x >= 0) click(d->window()->window(), r.cx(), r.cy());
    d->command("solver.go");
    u->watch.reset();
    return true;
  }, 400);
  // The setup tab: the reference once the solve has iterations and a metric, then a sample every tick.
  const int rows0 = preflop ? int(live_slot::kPfStats0) : int(live_slot::kTreeStats0);
  add(p + "-setup-tab", [u, p, doc, rows0] {
    Document*& d = doc();
    if (!d) return true;
    if (u->lost(p + "-setup-tab", d)) return true;
    if (!running(*d)) {
      if (u->watch.samples == 0 && d->job().state() != gs::api::JobState::kFinished) return false;
      u->judge(p + "-setup-tab", "the solve ended early", false, rows0);
      return true;
    }
    const bool measured = d->job().progress().iteration > 0 && !d->job().progress().metrics.empty();
    if (u->watch.samples == 0 && (!measured || u->h.waited() < 3)) return false;
    u->sample(*d);
    if (u->watch.samples < kSampleTicks) return false;
    if (u->watch.widths.size() < 2 && u->watch.samples < kMaxSampleTicks) return false;
    u->h.shot(d->window()->window(), p + "_setup_tab.png");
    u->judge(p + "-setup-tab", "setup tab while solving", false, rows0);
    d->command("view.tab.browser");
    u->watch.reset();
    return true;
  }, 200);
  // The Browser: a class picked (the combo tiles show), the pointer out of the window.
  add(p + "-browser", [u, p, doc] {
    Document*& d = doc();
    if (!d) return true;
    if (u->lost(p + "-browser", d)) return true;
    if (!running(*d)) {
      if (u->watch.samples > 0) u->judge(p + "-browser", "Browser while solving (the solve ended)");
      else u->h.record(p + "-browser", false, "the solve ended before the Browser was watched");
      return true;
    }
    if (u->watch.samples == 0) {
      if (d->browser().loading() || !d->browser().snapshot() || u->h.waited() < 4) return false;
      if (u->watch.clicked_at < 0) {
        // The first class in the acting seat's range; clicked, it stays the combo detail's class.
        const auto& vb = d->window()->global<ViewsBridge>();
        const auto cells = vb.get_grid_cells();
        int pick = 0;
        for (int k = int(cells->row_count()) - 1; k >= 0; --k)
          if (cells->row_data(size_t(k))->state == 0) pick = k;
        vb.invoke_cell_clicked(pick);
        d->window()->window().dispatch_pointer_exit_event();
        u->watch.clicked_at = u->h.waited();
        u->watch.picked = pick;
        u->h.info(p + "-pick", "clicked class " + std::to_string(pick) + " of " +
                                   std::to_string(cells->row_count()) + " cells; pinned " +
                                   std::to_string(vb.get_pinned_cell()));
        return false;
      }
      if (u->h.waited() < u->watch.clicked_at + 3 || d->browser().loading()) return false;
      u->watch.pinned = d->window()->global<ViewsBridge>().get_pinned_cell();
    }
    u->sample(*d);
    if (u->watch.samples < kSampleTicks) return false;
    if (u->watch.widths.size() < 2 && u->watch.samples < kMaxSampleTicks) return false;
    u->h.shot(d->window()->window(), p + "_browser.png");
    u->judge(p + "-browser", "Browser while solving", true);
    return true;
  }, 200);
  // The state text at its longest usual form: the solve stopped, the setup edited (stale). Two lines, whole.
  add(p + "-stop", [u, p, doc] {
    Document*& d = doc();
    if (!d) return true;
    if (u->lost(p + "-stop", d)) return true;
    if (u->h.waited() == 0) {
      if (d->tab() != gs::app::Tab::kTree) d->command("view.tab.tree");
      if (running(*d)) d->command("solver.stop");
      return false;
    }
    const auto st = d->job().state();
    if (st != gs::api::JobState::kStopped && st != gs::api::JobState::kFinished) return false;
    d->job().set_setup_edited();  // as an edit of the setup after the build: "… Rebuild to apply it."
    return true;
  }, 200);
  // The state text's box: whole at the default window size; then at the window's minimum size, where the preflop
  // tab's column is narrow enough that the text wraps, both lines whole (the box is two of the font's own lines
  // tall; the same LiveLines as the heads-up tab's).
  auto check_state_text = [u, preflop](Document& d, const std::string& step, bool want_wrapped) {
    auto& w = *d.window();
    const std::string text(w.global<TreeState>().get_job_phase_text());
    const auto r = live_probe(w.global<LiveLayout>(), preflop ? int(live_slot::kPfPhaseText)
                                                              : int(live_slot::kTreePhaseText));
    const auto size = w.window().size();
    const float scale = w.window().scale_factor();
    u->start();
    u->need(text.find("Rebuild to apply it.") != std::string::npos, "the state text is not the stale one");
    u->need(r.valid(), "no state text box");
    if (want_wrapped) u->need(r.wrapped, "the text takes one line (the check wants two)");
    u->need(!r.elided, "the text is elided");
    char buf[160];
    std::snprintf(buf, sizeof buf, "box %.0fx%.0f, %s, at window %.0fx%.0f", r.w, r.h,
                  r.wrapped ? "two lines" : "one line", size.width / scale, size.height / scale);
    u->h.shot(w.window(), step + ".png");
    u->h.record(step, u->ok, u->verdict("'" + text + "' whole; " + buf));
  };
  add(p + "-state-text", [u, p, doc, check_state_text] {
    Document*& d = doc();
    if (!d) return true;
    if (u->lost(p + "-state-text", d)) return true;
    if (u->h.waited() < 3) return false;  // the tab shows the stale text; the probe reported it
    check_state_text(*d, p + "-state-text", false);
    d->window()->window().set_size(slint::LogicalSize({960.0f, 640.0f}));  // DocumentWindow's minimum
    return true;
  });
  add(p + "-state-text-narrow", [u, p, preflop, doc, check_state_text] {
    Document*& d = doc();
    if (!d) return true;
    if (u->lost(p + "-state-text-narrow", d)) return true;
    if (u->h.waited() < 3) return false;  // relaid out; the probe reported again
    // The preflop tab's column is the narrower: there the text wraps (the heads-up tab's still fits one line).
    check_state_text(*d, p + "-state-text-narrow", preflop);
    d->window()->window().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    return true;
  });
  add(p + "-close", [u, doc] {
    Document*& d = doc();
    if (u->alive(d)) d->close_now();
    d = nullptr;
    return true;
  });
}

}  // namespace

void add_ua6_steps(const GateHooks& hooks) {
  auto u = std::make_shared<UA6>();
  u->h = hooks;
  add_window_steps(u, "hu", false);
  add_window_steps(u, "preflop", true);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(2300, "ua6", add_ua6_steps);

}  // namespace isolver
