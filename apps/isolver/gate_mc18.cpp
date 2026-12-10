// MC18 (GUI part): the gate's preflop node locking checks (iSolver --gate; docs/design/mc18.md §8). A heads-up
// push / fold 10bb window runs on the real nlhe_mccfr (exact metrics: the chart convention and the committed
// heads-up table; the gate's stub engines otherwise solve preflop windows, so this window is opened with the
// preflop engine named), builds and solves; at the root (the small blind to act) Node Locking opens seat-aware and
// editable; a class cell (Q2o) set to all-in and locked, the rest of the range moved to 30 % pushes by the slider
// and locked, Save applies; the preflop tab then shows the gains and each seat's exploit value, Stop on the big
// blind's gain is chosen, and the solve goes on against the lock (the big blind's exploit value grows). The locks
// are saved (Full) and the file opens with its locks read-only.
#include "gate_steps.hpp"

#include <algorithm>
#include <memory>
#include <nlohmann/json.hpp>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "document.hpp"
#include "node_lock_controller.hpp"
#include "preflop_tab.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;

struct MC18 {
  GateHooks h;
  Document* P = nullptr;  // the live push / fold window
  Document* R = nullptr;  // its saved file, opened
  fs::path file;
  bool ok = true;
  std::string why;
  int q2o = -1;
  int other = 0;            // the seat that is not locked (the big blind; seat ids follow the engine)
  double ev_bb_before = 0;  // the big blind's exploit value right after Apply
  std::string seat(int s) const { return "ev_seat" + std::to_string(s); }

  bool alive(const Document* d) const {
    if (!d) return false;
    for (auto* x : h.app->documents())
      if (x == d) return true;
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
  bool lost(const std::string& step, Document* d) {
    if (alive(d)) return false;
    h.record(step, false, "the window is gone (see the earlier mc18 steps)");
    return true;
  }
  // The preflop tab's Node locks rows, "label: value" joined.
  std::string lock_rows(Document* d) const {
    std::string t;
    const auto m = d->window()->global<PreflopState>().get_lock_rows();
    for (size_t i = 0; m && i < m->row_count(); ++i)
      if (const auto r = m->row_data(i)) t += (t.empty() ? "" : " | ") + std::string(r->label) + ": " + std::string(r->value);
    return t;
  }
  std::string lock_row(Document* d, const std::string& label) const {
    const auto m = d->window()->global<PreflopState>().get_lock_rows();
    for (size_t i = 0; m && i < m->row_count(); ++i)
      if (const auto r = m->row_data(i); r && std::string(r->label) == label) return std::string(r->value);
    return {};
  }
};

// The all-in share of class `cls` at `v` (the smallest over its in-range combos; -1 when none is in range).
double class_push(const gs::api::NodeView& v, int cls) {
  int allin = -1;
  for (size_t a = 0; a < v.header.actions.size(); ++a)
    if (v.header.actions[a].kind == gs::api::ActionKind::kAllIn) allin = int(a);
  if (allin < 0 || cls < 0) return -1;
  const auto& info = gs::app::class_table()[size_t(cls)];
  const size_t n = size_t(gs::app::kNumCombos), base = size_t(v.header.actor) * n;
  double lo = -1;
  for (int i = 0; i < info.count; ++i) {
    const size_t c = size_t(info.combos[size_t(i)]);
    if (v.reach.size() > base + c && !(v.reach[base + c] > 0)) continue;
    const double f = double(v.strategy[size_t(allin) * n + c]);
    lo = lo < 0 ? f : std::min(lo, f);
  }
  return lo;
}

gs::app::SpotDocument pushfold_on_mccfr() {
  gs::app::SpotDocument d = gs::app::preflop_document(gs::app::find_preflop_preset("pf_2_10bb")->setup);
  gs::app::SpotDocument::Engine e;
  e.engine_id = "nlhe_mccfr";
  e.threads = 2;
  e.options_json = nlohmann::json{{"mode", "deterministic"},
                                  {"traversals_per_iteration", 4096},
                                  {"batch", 256},
                                  {"seed", 3},
                                  {"terminal_model", "independent_classes"},
                                  {"tables_dir", (fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity").string()}}
                       .dump();
  d.engine = e;
  d.name = "MC18 push-fold locks";
  d.targets->target_metric = 0;
  d.targets->max_seconds = 0;
  d.targets->max_iterations = 8;
  return d;
}

int class_named(const std::string& name) {
  for (int c = 0; c < gs::app::kNumClasses; ++c)
    if (gs::app::class_table()[size_t(c)].name == name) return c;
  return -1;
}

}  // namespace

void add_mc18_steps(const GateHooks& hooks) {
  auto u = std::make_shared<MC18>();
  u->h = hooks;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };

  add("mc18-open", [u] {
    u->h.clear_events();
    // The preset's own engine is pushfold_exact (no locks) and the gate's stub engines run preflop windows on the
    // synthetic engine: name nlhe_mccfr for this window only.
    const std::string keep = u->h.app->options().preflop_engine_id;
    u->h.app->set_preflop_engine("nlhe_mccfr");
    u->P = u->h.app->open_spot_document(pushfold_on_mccfr());
    u->h.app->set_preflop_engine(keep);
    if (!u->P || !u->P->workspace()) {
      u->h.record("mc18-open", false, "no window for the push / fold spot");
      return true;
    }
    u->P->window()->window().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    u->start();
    u->need(u->P->workspace()->preflop() && u->P->preflop_tab(), "a preflop window");
    u->need(u->P->workspace()->engine_id() == "nlhe_mccfr", "on nlhe_mccfr (" + u->P->workspace()->engine_id() + ")");
    u->h.record("mc18-open", u->ok, u->verdict("heads-up push / fold 10bb on " + u->P->workspace()->engine_id()));
    if (u->ok) u->P->command("tree.build");
    return true;
  });
  add("mc18-build", [u] {
    if (u->lost("mc18-build", u->P)) return true;
    const auto st = u->P->workspace()->job().state();
    if (st == gs::api::JobState::kFailed) {
      u->h.record("mc18-build", false, "build failed: " + u->P->workspace()->job().progress().error.message);
      return true;
    }
    if (st != gs::api::JobState::kReady) return false;
    u->P->command("solver.go");
    return true;
  }, 400);
  add("mc18-solve", [u] {
    if (u->lost("mc18-solve", u->P)) return true;
    auto& ws = *u->P->workspace();
    if (ws.job().state() != gs::api::JobState::kFinished) return false;
    u->start();
    const auto caps = ws.capabilities();
    u->need(caps && caps->node_locking, "the live job can lock");
    u->need(ws.job().metric("ev_seat0") && ws.job().metric("ev_seat1"), "exact seat values");
    u->h.record("mc18-solve", u->ok, u->verdict("8 iterations: " + ws.job().status_line()));
    u->P->command("view.tab.browser");
    return true;
  }, 600);
  // Node Locking at the root: enabled by the node's flags, seat-aware, editable.
  add("mc18-nodelock-open", [u] {
    if (u->lost("mc18-nodelock-open", u->P)) return true;
    if (u->P->browser().loading() || !u->P->browser().snapshot() || u->h.waited() < 2) return false;
    const auto& node = u->P->browser().snapshot()->node();
    u->start();
    u->need(node.header.kind == gs::api::NodeKind::kDecision && node.flags.locks, "a lockable preflop decision");
    u->need(u->P->menu_state("analysis.node_locking").enabled, "Analysis ▸ Node Locking… enabled");
    u->other = 1 - node.header.actor;
    u->need(node.header.actor == 0 || node.header.actor == 1, "a heads-up actor");
    u->h.record("mc18-nodelock-enabled", u->ok, u->verdict("root '" + node.header.path + "', actor " + std::to_string(node.header.actor)));
    u->P->command("analysis.node_locking");
    return true;
  });
  add("mc18-nodelock-edit", [u] {
    if (u->lost("mc18-nodelock-edit", u->P)) return true;
    auto* nl = u->P->node_lock();
    if (!nl || !nl->is_open() || !nl->window()) {
      if (u->h.waited() < 10) return false;
      u->h.record("mc18-nodelock-edit", false, "Node Locking did not open");
      return true;
    }
    if (u->h.waited() < 2 || nl->fetching()) return false;
    auto* w = nl->window();
    auto& m = nl->model();
    u->start();
    u->need(!w->get_read_only() && w->get_can_edit() && w->get_can_save(), "editable");
    u->need(m.class_mode(), "class mode at a preflop node");
    const std::string note(w->get_seat_note());
    u->need(note.find(" to act · seat ") != std::string::npos && note.find(" of 2 · locks hold per hand class") != std::string::npos,
            "the seat note ('" + note + "')");
    const std::string heading(w->get_node_heading());
    u->need(heading.find("r:") == std::string::npos, "no legacy-format id in the heading ('" + heading + "')");
    // A class cell: Q2o all-in, locked.
    u->q2o = class_named("Q2o");
    w->invoke_cell_clicked(u->q2o);
    w->invoke_cell_hovered(u->q2o);
    const auto rows = m.slider_rows();
    int push = -1;
    for (size_t i = 0; i < rows.size(); ++i)
      if (m.node().header.actions[size_t(rows[i].engine_action)].kind == gs::api::ActionKind::kAllIn) push = int(i);
    u->need(push >= 0, "an all-in slider");
    u->need(m.selected_classes() == std::vector<int>{u->q2o}, "the click selects Q2o");
    if (push >= 0) w->invoke_action_set_full(push);
    w->invoke_action(slint::SharedString("lock_selected"));
    u->need(m.locked_classes() == std::vector<int>{u->q2o}, "Q2o locked");
    // The rest of the range: 30 % all-in by the slider (EV-aware moves, class-symmetric), locked.
    w->invoke_criterion_changed(1);  // Unlocked
    w->invoke_action(slint::SharedString("select_all"));
    if (push >= 0) w->invoke_slider_moved(push, 30.0f);
    const auto after = m.slider_rows();
    const double pct = push >= 0 ? after[size_t(push)].pct : -1;
    u->need(pct > 29.0 && pct < 31.0, "the slider at 30 % (" + std::to_string(pct) + ")");
    w->invoke_action(slint::SharedString("lock_selected"));
    u->need(m.locked_classes().size() == 169, "every class locked (" + std::to_string(m.locked_classes().size()) + ")");
    const std::string status(w->get_status_summary());
    u->need(status.starts_with("Locked: 169 classes"), "status '" + status + "'");
    u->h.shot(w->window(), "mc18_nodelock.png");
    u->h.record("mc18-nodelock-edit", u->ok,
                u->verdict(std::string(w->get_node_heading()) + "; " + note + "; " + status));
    u->h.clear_events();
    w->invoke_action(slint::SharedString("save"));
    return true;
  }, 60);
  add("mc18-applied", [u] {
    if (u->lost("mc18-applied", u->P)) return true;
    auto* nl = u->P->node_lock();
    if ((nl && nl->busy()) || !u->h.saw("nodelock-saved")) {
      if (u->h.waited() < 100) return false;
      u->h.record("mc18-applied", false, "Save did not apply the locks");
      return true;
    }
    auto& ws = *u->P->workspace();
    // The job re-measures at once; the preflop tab shows the gains and the exploit's value.
    if (!ws.job().metric("gain_pct_seat" + std::to_string(u->other)) && u->h.waited() < 100) return false;
    if (ws.tab() != gs::app::Tab::kTree) u->P->command("view.tab.tree");
    if (u->h.waited() < 3) return false;
    u->start();
    auto* pf = u->P->preflop_tab();
    const auto& tab = pf->model();
    u->need(!ws.locks_doc().empty() && ws.unlocked_values().has_value(), "locks and the values before them");
    if (const auto* snap = u->P->browser().snapshot(); snap && snap->node().header.path == "-") {
      const double q = class_push(snap->node(), u->q2o);
      u->need(q > 0.999, "Q2o pushes always at the root (" + std::to_string(q) + ")");
    }
    u->need(u->P->window()->global<PreflopState>().get_locks_shown(), "the Node locks section");
    const std::string gain = u->lock_row(u->P, "Gain");
    u->need(gain.find("% pot") != std::string::npos, "the gains ('" + gain + "')");
    const std::string bb = u->lock_row(u->P, tab.seat_name(u->other) + " exploit");
    u->need(!bb.empty() && bb.find("before the locks") != std::string::npos, "the big blind's exploit value ('" + bb + "')");
    const size_t o = size_t(u->other);
    if (const auto e1 = ws.job().metric(u->seat(u->other)); e1 && ws.unlocked_values() && ws.unlocked_values()->ev.size() > o &&
                                                           ws.unlocked_values()->ev[o])
      u->ev_bb_before = *e1 - *ws.unlocked_values()->ev[o];
    u->h.record("mc18-applied", u->ok, u->verdict(u->lock_rows(u->P)));
    // Stop on the big blind's gain (Targets::target_seat), and more iterations.
    auto& ts = u->P->window()->global<TreeState>();
    ts.invoke_choice_set(slint::SharedString("pf.stop_on"), u->other + 1);
    ts.invoke_field_edited(gs::app::PreflopTabModel::kMaxIterations, "48");
    ts.invoke_field_done(gs::app::PreflopTabModel::kMaxIterations);
    return true;
  }, 200);
  add("mc18-target-seat", [u] {
    if (u->lost("mc18-target-seat", u->P)) return true;
    if (u->h.waited() < 2) return false;
    auto& ws = *u->P->workspace();
    u->start();
    const auto& ps = u->P->window()->global<PreflopState>();
    u->need(ws.go_targets().target_seat == u->other && ps.get_stop_on() == u->other + 1, "Stop on the big blind's gain");
    u->need(ps.get_target_unit() == "% pot", "the target in % pot ('" + std::string(ps.get_target_unit()) + "')");
    u->need(ws.go_targets().max_iterations == 48, "48 iterations");
    u->h.shot(u->P->window()->window(), "mc18_preflop_locks_applied.png");
    u->h.record("mc18-target-seat", u->ok, u->verdict(std::string(ps.get_target_label())));
    u->P->command("solver.go");
    return true;
  });
  add("mc18-solve-locked", [u] {
    if (u->lost("mc18-solve-locked", u->P)) return true;
    auto& ws = *u->P->workspace();
    if (ws.job().state() != gs::api::JobState::kFinished || ws.job().progress().iteration < 48) {
      if (ws.job().state() == gs::api::JobState::kFailed) {
        u->h.record("mc18-solve-locked", false, "failed: " + ws.job().progress().error.message);
        return true;
      }
      // Finished early (the gain reached its target?): say so rather than time out.
      if (ws.job().state() == gs::api::JobState::kFinished && ws.job().progress().iteration > 8 && u->h.waited() > 20) {
        u->h.record("mc18-solve-locked", false, "stopped at iteration " + std::to_string(ws.job().progress().iteration) +
                                                    ": " + ws.job().status_line());
        return true;
      }
      return false;
    }
    if (u->h.waited() < 3) return false;
    u->start();
    const auto& tab = u->P->preflop_tab()->model();
    const std::string bb = u->lock_row(u->P, tab.seat_name(u->other) + " exploit");
    const auto e1 = ws.job().metric(u->seat(u->other));
    const size_t o = size_t(u->other);
    double now = 0;
    if (e1 && ws.unlocked_values() && ws.unlocked_values()->ev.size() > o && ws.unlocked_values()->ev[o])
      now = *e1 - *ws.unlocked_values()->ev[o];
    u->need(bb.starts_with("+"), "the big blind wins against the lock ('" + bb + "')");
    u->need(now > u->ev_bb_before, "its exploit value grew (" + std::to_string(u->ev_bb_before) + " -> " +
                                       std::to_string(now) + " mbb/hand)");
    const auto g1 = ws.job().metric("gain_pct_seat" + std::to_string(u->other));
    u->need(g1 && *g1 < 1.0, "the big blind's gain small");
    u->need(!ws.job().stats().gains.empty(), "the run details list the gains");
    u->h.shot(u->P->window()->window(), "mc18_preflop_locks_solved.png");
    u->h.record("mc18-solve-locked", u->ok, u->verdict(u->lock_rows(u->P)));
    u->P->command("view.tab.browser");
    return true;
  }, 900);
  add("mc18-browser-marks", [u] {
    if (u->lost("mc18-browser-marks", u->P)) return true;
    if (u->P->browser().loading() || !u->P->browser().snapshot() || u->h.waited() < 3) return false;
    u->start();
    const auto& vb = u->P->window()->global<ViewsBridge>();
    const std::string note(vb.get_node_lock_note());
    u->need(vb.get_node_locked() && note == "Locked: all hands", "the node panel's lock note ('" + note + "')");
    u->need(u->P->views().locked_classes().size() == 169, "every grid class marked locked");
    u->h.shot(u->P->window()->window(), "mc18_browser_locked.png");
    u->h.record("mc18-browser-marks", u->ok, u->verdict(note));
    // Save Full (the locks section), then open the file.
    u->file = u->h.docs / "mc18_pushfold_locked.isol";
    auto& ws = *u->P->workspace();
    if (ws.perform_save_solution(gs::api::SaveMode::kFull).kind == gs::app::Outcome::Kind::kNeedsPath)
      ws.save_to(u->file);
    return true;
  });
  add("mc18-save", [u] {
    if (u->lost("mc18-save", u->P)) return true;
    auto& ws = *u->P->workspace();
    if (ws.saving_solution() || !fs::exists(u->file)) {
      if (u->h.waited() < 200) return false;
      u->h.record("mc18-save", false, "no saved file");
      return true;
    }
    u->h.record("mc18-save", true, "saved " + u->file.filename().string() + " (Full, with its locks)");
    u->R = u->h.app->open_path(u->file);
    if (u->R) u->R->window()->window().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    return true;
  }, 300);
  add("mc18-open-file", [u] {
    if (!u->R || u->lost("mc18-open-file", u->R)) {
      if (!u->R) u->h.record("mc18-open-file", false, "File ▸ Open made no window");
      return true;
    }
    auto& ws = *u->R->workspace();
    if (ws.loader().phase() != gs::app::SolutionLoader::Phase::kOpen || u->R->browser().loading() ||
        !u->R->browser().snapshot() || u->h.waited() < 3)
      return false;
    u->start();
    const auto& node = u->R->browser().snapshot()->node();
    u->need(ws.browse_mode() && !ws.locks_doc().empty(), "the file's locks (Solution::locks_json)");
    u->need(!node.flags.locks && u->R->menu_state("analysis.node_locking").enabled,
            "Node Locking enabled read-only where the file's locks hold");
    u->h.record("mc18-open-file", u->ok, u->verdict(std::to_string(ws.locks_doc().locks.size()) + " lock entr(ies)"));
    u->R->command("analysis.node_locking");
    return true;
  }, 400);
  add("mc18-read-only", [u] {
    if (u->lost("mc18-read-only", u->R)) return true;
    auto* nl = u->R->node_lock();
    if (!nl || !nl->is_open() || !nl->window()) {
      if (u->h.waited() < 10) return false;
      u->h.record("mc18-read-only", false, "Node Locking did not open on the file");
      return true;
    }
    if (u->h.waited() < 2 || nl->fetching()) return false;
    auto* w = nl->window();
    u->start();
    const std::string banner(w->get_banner_text());
    u->need(w->get_read_only() && !w->get_can_edit() && !w->get_can_save(), "read-only");
    u->need(banner.find("opened solution files") != std::string::npos, "the banner ('" + banner + "')");
    u->need(nl->model().locked_classes().size() == 169, "the locked classes shown");
    const double q = class_push(nl->model().node(), u->q2o);
    u->need(q > 0.999, "the file's root: Q2o pushes always (" + std::to_string(q) + ")");
    u->h.shot(w->window(), "mc18_nodelock_read_only.png");
    u->h.record("mc18-read-only", u->ok, u->verdict(banner));
    nl->close();
    return true;
  });
  auto close_step = [u, &add](const std::string& name, bool file) {
    add(name, [u, name, file] {
      Document*& d = file ? u->R : u->P;
      if (!d) return true;
      if (u->alive(d) && u->h.waited() == 0) d->command("file.close");
      if (auto* c = u->h.app->confirm_dialog(); c && (*c)->window().is_visible()) {
        u->h.app->answer_confirm(DialogChoice::kDestructive);
        return false;
      }
      if (u->alive(d)) return false;
      d = nullptr;
      if (u->h.doc) u->h.doc->window()->show();
      return true;
    }, 120);
  };
  close_step("mc18-close-file", true);
  close_step("mc18-close", false);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(2200, "mc18", add_mc18_steps);

}  // namespace isolver
