// MC18 (GUI part): preflop node locking in the app core (docs/design/mc18.md §6 and §8). On live nlhe_mccfr jobs:
// the per-node gate (Workspace::node_lock_access, by NodeFlags::locks in preflop documents), the seat-aware class
// editor (NodeLockModel's class mode: an N-seat actor, whole-class selection, class rows written into all their
// combos, class-symmetric sliders and pastes), the hand-class conflict sheet, gains and Targets::target_seat in the
// preflop tab, the exploit's value against the values from before the locks, and the locks through Save, Save As,
// an opened file (read-only) and Continue Solving.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "app/app_model.hpp"
#include "app/cards.hpp"
#include "app/node_lock.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/spot_document.hpp"
#include "app/workspace.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr size_t N = size_t(kNumCombos);

AppPaths paths_in(const test::TempDir& tmp) {
  AppPaths p = AppPaths::under(tmp / "config");
  p.templates_dir = test::source_path("schemas/examples");
  return p;
}

bool tick_until(Workspace& w, ManualPoster& ui, double seconds, const std::function<bool()>& pred) {
  return test::wait_until(seconds, [&] {
    ui.drain();
    w.tick();
    ui.drain();
    return pred();
  });
}

bool settled(Workspace& w, ManualPoster& ui) {
  return tick_until(w, ui, 30, [&] { return w.browser().snapshot() && !w.browser().loading(); });
}

// A push / fold preset on the real nlhe_mccfr (the app picks pushfold_exact for these presets: the document names
// the engine). `exact`: the chart convention with the committed heads-up table, so the exact evaluator reports
// nashconv_mbb, ev_seat<s> and, with locks, gain_pct_seat<s>.
SpotDocument mccfr_doc(const std::string& preset, bool exact, uint32_t iterations, const std::string& tables_dir = {}) {
  SpotDocument d = preflop_document(find_preflop_preset(preset)->setup);
  json o = {{"mode", "deterministic"}, {"traversals_per_iteration", exact ? 4096 : 1024}, {"batch", 256}, {"seed", 3}};
  if (exact) {
    o["terminal_model"] = "independent_classes";
    o["tables_dir"] = tables_dir.empty() ? test::source_path("tests/data/equity") : tables_dir;
  }
  SpotDocument::Engine e;
  e.engine_id = "nlhe_mccfr";
  e.threads = 2;
  e.options_json = o.dump();
  d.engine = e;
  d.targets->target_metric = 0;
  d.targets->max_seconds = 0;
  d.targets->max_iterations = iterations;
  return d;
}

bool solve(Workspace& w, ManualPoster& ui) {
  if (!w.perform("tree.build").ok()) return false;
  if (!tick_until(w, ui, 60, [&] { return w.job().state() == api::JobState::kReady; })) return false;
  if (!w.perform("solver.go").ok()) return false;
  return tick_until(w, ui, 120, [&] { return w.job().state() == api::JobState::kFinished; }) && settled(w, ui);
}

bool go_to(Workspace& w, ManualPoster& ui, const std::string& path) {
  w.browser().go_to(path);
  return tick_until(w, ui, 30, [&] {
    return w.browser().snapshot() && !w.browser().loading() && w.browser().snapshot()->node().header.path == path;
  });
}

bool open_editor(NodeLockModel& m, const Workspace& w, const api::NodeView& node) {
  const Workspace::NodeLockAccess a = w.node_lock_access(node);
  return a.enabled && m.open(node, w.locks_doc(), !a.editable, false, {}, ActionPalette{}, BandOrder::kAggressiveFirst,
                             NumberFormat{});
}

int display_index_of(const NodeLockModel& m, api::ActionKind kind) {
  const auto rows = m.slider_rows();
  for (size_t i = 0; i < rows.size(); ++i)
    if (m.node().header.actions[size_t(rows[i].engine_action)].kind == kind) return int(i);
  return -1;
}

int engine_index_of(const api::NodeView& v, api::ActionKind kind) {
  for (size_t a = 0; a < v.header.actions.size(); ++a)
    if (v.header.actions[a].kind == kind) return int(a);
  return -1;
}

int class_index(const std::string& name) {
  for (int c = 0; c < kNumClasses; ++c)
    if (class_table()[size_t(c)].name == name) return c;
  return -1;
}

// The largest difference between two in-range combos of one class in `rows` (k x 1326), over every class.
double max_class_spread(const std::vector<float>& rows, int k, const api::NodeView& v) {
  double worst = 0;
  const size_t base = size_t(v.header.actor) * N;
  for (const auto& info : class_table())
    for (int a = 0; a < k; ++a) {
      double lo = 2, hi = -1;
      for (int i = 0; i < info.count; ++i) {
        const size_t c = size_t(info.combos[size_t(i)]);
        if (!(v.reach[base + c] > 0)) continue;
        lo = std::min(lo, double(rows[size_t(a) * N + c]));
        hi = std::max(hi, double(rows[size_t(a) * N + c]));
      }
      if (hi >= lo) worst = std::max(worst, hi - lo);
    }
  return worst;
}

// The three-way class table (threeway.gseq, about 21 MB) is generated on request (`gs_equity_tables generate
// --tables threeway`), not committed: GPUSOLVER_EQUITY_DIR, then the default equity cache. Empty when absent.
fs::path threeway_tables_dir() {
  std::vector<fs::path> dirs;
  if (const char* e = std::getenv("GPUSOLVER_EQUITY_DIR"); e && *e) dirs.emplace_back(e);
#if defined(__APPLE__)
  if (const char* h = std::getenv("HOME"); h && *h) dirs.push_back(fs::path(h) / "Library" / "Caches" / "gpusolver" / "equity");
#else
  if (const char* x = std::getenv("XDG_CACHE_HOME"); x && *x) dirs.push_back(fs::path(x) / "gpusolver" / "equity");
  if (const char* h = std::getenv("HOME"); h && *h) dirs.push_back(fs::path(h) / ".cache" / "gpusolver" / "equity");
#endif
  for (const auto& d : dirs)
    if (fs::exists(d / "threeway.gseq")) return d;
  return {};
}

const PreflopTabModel::InfoRow* row_named(const std::vector<PreflopTabModel::InfoRow>& rows, const std::string& label) {
  for (const auto& r : rows)
    if (r.label == label) return &r;
  return nullptr;
}

}  // namespace

// The gate: a live nlhe_mccfr job's preflop decisions lock; pushfold_exact's do not (its capability is off), and its
// tab still says so.
TEST(app_mc18_preflop_lock_access) {
  test::TempDir tmp("mc18a");
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
  Workspace* w = app.new_window(mccfr_doc("pf_2_10bb", true, 2));
  CHECK(w && w->preflop() && w->engine_id() == "nlhe_mccfr");
  if (!w) return;
  CHECK(solve(*w, ui));
  const auto caps = w->capabilities();
  CHECK(caps && caps->node_locking);
  const api::NodeView& root = w->browser().snapshot()->node();
  CHECK(root.header.kind == api::NodeKind::kDecision && root.flags.locks);
  const Workspace::NodeLockAccess a = w->node_lock_access(root);
  CHECK(a.enabled && a.editable && a.reason.empty());
  PreflopTabModel tab(*w);
  for (const auto& n : tab.capability_notes()) CHECK(!n.starts_with("No node locking"));
  CHECK(!tab.locks_shown());

  // pushfold_exact (the preset's own engine): no locking, so the window stays closed where nothing is locked.
  SpotDocument pf = preflop_document(find_preflop_preset("pf_2_10bb")->setup);
  SpotDocument::Engine e;
  e.engine_id = "pushfold_exact";
  e.options_json = json{{"tables_dir", test::source_path("tests/data/equity")}}.dump();
  pf.engine = e;
  pf.targets->max_iterations = 2;
  pf.targets->max_seconds = 0;
  Workspace* x = app.new_window(pf);
  CHECK(x && x->engine_id() == "pushfold_exact");
  if (!x) return;
  CHECK(solve(*x, ui));
  const api::NodeView& xr = x->browser().snapshot()->node();
  CHECK(!xr.flags.locks);
  const Workspace::NodeLockAccess xa = x->node_lock_access(xr);
  // The refusal names the engine that locks (push / fold presets keep pushfold_exact; mc18.md §8.5 question 1).
  CHECK(!xa.enabled && !xa.editable &&
        xa.reason == "Node locking needs the nlhe_mccfr engine; this solve runs on pushfold_exact.");
  PreflopTabModel xtab(*x);
  const auto notes = xtab.capability_notes();
  CHECK(std::find(notes.begin(), notes.end(), "No node locking: locking needs the nlhe_mccfr engine.") != notes.end());
  const auto xrows = xtab.lock_rows();
  const auto* xgain = row_named(xrows, "Gain");
  CHECK(xgain && xgain->value == "not reported here: locking needs the nlhe_mccfr engine");
}

// The seat-aware class editor on a three-handed job, at the second seat to act: one combo selects its class, the
// lock document writes each class's row into all its combos, sliders and pastes stay class-symmetric, and the
// engine accepts it all without symmetrizing anything.
TEST(app_mc18_seat_aware_class_editor) {
  test::TempDir tmp("mc18b");
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
  Workspace* w = app.new_window(mccfr_doc("pf_3_10bb", false, 2));
  CHECK(w && w->engine_id() == "nlhe_mccfr" && w->seat_count() == 3);
  if (!w) return;
  CHECK(solve(*w, ui));
  const int first = w->browser().snapshot()->node().header.actor;
  CHECK(go_to(*w, ui, "F"));  // the first seat folds: the next of three seats acts
  const api::NodeView node = w->browser().snapshot()->node();
  CHECK(node.header.kind == api::NodeKind::kDecision && node.header.actor != first && node.flags.locks);
  CHECK(node.header.board.empty() && node.seats.size() == 3);
  const int k = int(node.header.actions.size());
  const int allin = engine_index_of(node, api::ActionKind::kAllIn);
  const int fold = engine_index_of(node, api::ActionKind::kFold);
  CHECK(k == 2 && allin >= 0 && fold >= 0);

  NodeLockModel m;
  CHECK(open_editor(m, *w, node));
  CHECK(m.class_mode() && m.can_edit());
  const std::string pos = node.seats[size_t(node.header.actor)].role;
  CHECK(m.actor_label() == pos);
  int seat_pos = -1;
  for (size_t i = 0; i < node.seats.size(); ++i)
    if (node.seats[i].index == node.header.actor) seat_pos = int(i);
  CHECK(m.seat_note() == pos + " to act · seat " + std::to_string(seat_pos + 1) + " of 3 · locks hold per hand class");

  // One combo (a tile click) selects its whole class; so does a filter naming one combo.
  const int aks = class_index("AKs");
  const int as_ks = combo_index(*parse_card("As"), *parse_card("Ks"));
  CHECK(class_of_combo()[size_t(as_ks)] == aks);
  m.clear_selection();
  m.toggle_combo(as_ks);
  CHECK(m.selected_classes() == std::vector<int>{aks});
  int sel = 0;
  for (int i = 0; i < class_table()[size_t(aks)].count; ++i) sel += m.selection_mask()[size_t(class_table()[size_t(aks)].combos[size_t(i)])];
  CHECK_EQ(sel, 4);
  CHECK(m.selection_summary().starts_with("1 class · "));
  m.toggle_combo(as_ks);  // and off again, all four
  CHECK(m.selected_combos() == 0.0);
  CHECK(m.apply_expression("AsKs").empty());
  CHECK(m.selected_classes() == std::vector<int>{aks});

  // Lock AKs to all-in: the entry covers exactly AKs's four combos, with one row.
  m.set_selection_to_action(allin);
  m.lock_selected();
  CHECK(m.status_summary().starts_with("Locked: 1 class ("));
  const LockDoc d = m.build_locks_doc();
  CHECK_EQ(d.locks.size(), size_t(1));
  if (d.locks.size() != 1) return;
  const LockEntry& e = d.locks[0];
  CHECK(e.lock && e.path == node.header.path && e.combos.size() == N);
  int masked = 0;
  for (size_t c = 0; c < N; ++c)
    if (e.combos[c]) {
      ++masked;
      CHECK(class_of_combo()[c] == aks);
      CHECK(e.strategy[size_t(allin) * N + c] == 1.0f && e.strategy[size_t(fold) * N + c] == 0.0f);
    }
  CHECK_EQ(masked, 4);
  const api::LockResult chk = w->check_locks(format_locks_json(d));
  CHECK(chk.status.ok() && chk.errors.empty() && chk.conflicts.empty());
  CHECK(chk.rows == 4 && chk.max_symmetry_adjustment.size() == 1);
  if (!chk.max_symmetry_adjustment.empty()) CHECK(chk.max_symmetry_adjustment[0] == 0.0);
  const api::LockResult app_r = w->apply_locks(format_locks_json(d), &node);
  CHECK(app_r.applied && !w->locks_doc().empty());
  CHECK(settled(*w, ui));
  CHECK(summarize_node_locks(w->locks_doc(), w->browser().snapshot()->node()).locked_classes == std::vector<int>{aks});

  // A frequency lock (the seat folds 40 %): adjust_lock_strategy's moves, made exactly class-symmetric.
  NodeLockModel f;
  CHECK(open_editor(f, *w, w->browser().snapshot()->node()));
  CHECK(f.locked_classes() == std::vector<int>{aks});  // the lock in effect, read back
  f.set_criterion(LockSelectCriterion::kUnlocked);
  f.select_all();
  const int fold_row = display_index_of(f, api::ActionKind::kFold);
  CHECK(fold_row >= 0 && f.move_slider(fold_row, 40.0));
  CHECK(std::abs(f.slider_rows()[size_t(fold_row)].pct - 40.0) < 0.5);
  const api::NodeView adj = f.adjusted_node_view();
  CHECK(max_class_spread(adj.strategy, k, adj) < 1e-6);
  f.lock_selected();
  const api::LockResult fchk = w->check_locks(f.build_locks_json());
  CHECK(fchk.status.ok() && fchk.conflicts.empty() && fchk.max_symmetry_adjustment.size() == 1);
  if (fchk.max_symmetry_adjustment.size() == 1) CHECK(fchk.max_symmetry_adjustment[0] < 1e-6);

  // A per-combo paste becomes its classes' means: AsKs 0.2 / 0.8, the other AKs 0.4 / 0.6 -> 0.35 / 0.65.
  LockDoc pd;
  LockEntry pe;
  pe.path = node.header.path;
  for (const auto& a : node.header.actions) pe.actions.push_back(a.token);
  pe.strategy.assign(size_t(k) * N, 0.0f);
  pe.combos.assign(N, 0);
  for (int i = 0; i < class_table()[size_t(aks)].count; ++i) {
    const size_t c = size_t(class_table()[size_t(aks)].combos[size_t(i)]);
    const float push = int(c) == as_ks ? 0.8f : 0.6f;
    pe.strategy[size_t(allin) * N + c] = push;
    pe.strategy[size_t(fold) * N + c] = 1.0f - push;
    pe.combos[c] = 1;
  }
  pd.locks.push_back(pe);
  CHECK(f.paste_strategy(format_locks_json(pd)).empty());
  const api::NodeView pasted = f.adjusted_node_view();
  for (int i = 0; i < class_table()[size_t(aks)].count; ++i) {
    const size_t c = size_t(class_table()[size_t(aks)].combos[size_t(i)]);
    CHECK(std::abs(pasted.strategy[size_t(allin) * N + c] - 0.65f) < 1e-6f);
  }
}

// A document that splits a class (one combo of AKs locked) is a hand-class conflict: the engine names the class,
// and the sheet offers neither the whole-class apply nor a rebuild. The heads-up sheet is unchanged.
TEST(app_mc18_class_conflict_sheet) {
  test::TempDir tmp("mc18c");
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
  Workspace* w = app.new_window(mccfr_doc("pf_2_10bb", true, 2));
  CHECK(w && solve(*w, ui));
  if (!w) return;
  const api::NodeView& root = w->browser().snapshot()->node();
  const int k = int(root.header.actions.size());
  LockDoc d;
  LockEntry e;
  e.path = root.header.path;
  for (const auto& a : root.header.actions) e.actions.push_back(a.token);
  e.strategy.assign(size_t(k) * N, 0.0f);
  e.combos.assign(N, 0);
  const int as_ks = combo_index(*parse_card("As"), *parse_card("Ks"));
  e.strategy[size_t(as_ks)] = 1.0f;
  e.combos[size_t(as_ks)] = 1;
  d.locks.push_back(e);
  const api::LockResult r = w->check_locks(format_locks_json(d));
  d.isomorphism = "apply_to_class";
  const api::LockResult rc = w->check_locks(format_locks_json(d));
  CHECK(!r.status.ok() && !r.conflicts.empty() && !r.rebuild_offer);
  const LockConflictSheet s = lock_conflict_sheet(r, rc, true, false);
  CHECK(s.class_mode && s.title == "Hand Class Conflict" && !s.can_apply_class && !s.can_rebuild);
  CHECK(s.intro.find("hand class") != std::string::npos && s.memory_text.empty());
  CHECK(s.rows.size() == r.conflicts.size() && !s.rows.empty());
  if (!s.rows.empty()) {
    CHECK(s.rows[0].reason == r.conflicts[0].reason && s.rows[0].reason.find("AKs") != std::string::npos);
    CHECK(s.rows[0].path == r.conflicts[0].path);
  }

  // The heads-up (suit isomorphism) sheet: whole-class apply when the class check passes, the rebuild offer.
  api::LockResult hu;
  hu.conflicts.push_back({0, "X/X/D3c", "X/X/D3d", {"3d"}, "isomorphic runouts"});
  hu.rebuild_offer = true;
  hu.bytes = 100ull << 20;
  hu.bytes_without_isomorphism = 300ull << 20;
  const LockConflictSheet h = lock_conflict_sheet(hu, api::LockResult{}, false, true);
  CHECK(!h.class_mode && h.title == "Suit Isomorphism Conflict" && h.can_apply_class && h.can_rebuild);
  CHECK(h.rows.size() == 1 && h.rows[0].runouts == "3d" && !h.note.empty());
  CHECK(h.rebuild_label == "Rebuild Without Isomorphism (+200.0 MB)" && h.memory_text.find("300.0 MB") != std::string::npos);
}

// After Apply: the gains (exact games), Stop on a seat's gain (Targets::target_seat, one undo step, the target in
// % pot), and the exploit's value against the values from before the lock. Stop on lists a seat only once its gain
// is reported. Review fix: Clear keeps the values from before the first lock, and a second lock applied right after
// the Clear compares against them, not against the values the first lock's solve left (mc18.md §8.6).
TEST(app_mc18_gains_target_seat_and_exploit_value) {
  test::TempDir tmp("mc18d");
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
  Workspace* w = app.new_window(mccfr_doc("pf_2_10bb", true, 8));
  CHECK(w && solve(*w, ui));
  if (!w) return;
  CHECK(w->job().metric("ev_seat0") && w->job().metric("ev_seat1") && !w->job().metric("gain_pct_seat0"));
  PreflopTabModel tab(*w);
  CHECK(!tab.locks_shown());
  // No gain is reported before a lock: Stop on offers only the primary metric, and the Gain row says why.
  CHECK(tab.choice_items("pf.stop_on").size() == 1 && tab.choice("pf.stop_on") == 0 && tab.stop_on_seats().empty());
  {
    const auto g0rows = tab.lock_rows();
    const auto* g0 = row_named(g0rows, "Gain");
    CHECK(g0 && g0->value == "reported once a lock is applied (this game is exact)");
  }
  // The HU seat note counts seats in the engine's order (BB, SB): the small blind, first to act, is seat 2 of 2.
  {
    NodeLockModel sn;
    CHECK(open_editor(sn, *w, w->browser().snapshot()->node()));
    CHECK(sn.actor_label().find("SB") != std::string::npos);
    CHECK(sn.seat_note() == sn.actor_label() + " to act · seat 2 of 2 · locks hold per hand class");
  }

  // The root actor (the small blind) pushes 30 %: a frequency lock on every class, applied.
  const api::NodeView root = w->browser().snapshot()->node();
  const int actor = root.header.actor;
  const int other = 1 - actor;
  NodeLockModel m;
  CHECK(open_editor(m, *w, root));
  const int push_row = display_index_of(m, api::ActionKind::kAllIn);
  CHECK(push_row >= 0 && m.move_slider(push_row, 30.0));
  m.lock_all();
  const double ev_before = *w->job().metric("ev_seat" + std::to_string(other));
  const api::LockResult r = w->apply_locks(m.build_locks_json(), &root);
  CHECK(r.applied);
  CHECK(w->unlocked_values() && w->unlocked_values()->ev.size() == 2 && w->unlocked_values()->iteration == 8);
  if (w->unlocked_values()) CHECK(w->unlocked_values()->ev[size_t(other)] == ev_before);
  {  // until the re-measure lands, the Gain row waits for it
    const auto g1rows = tab.lock_rows();
    const auto* g1 = row_named(g1rows, "Gain");
    CHECK(g1 && (g1->value.find("% pot") != std::string::npos ||
                 g1->value == "waiting for the next measure after Apply"));
  }
  // The job re-measures at once: the gains appear, and Stop on lists both seats.
  CHECK(tick_until(*w, ui, 30, [&] {
    return w->job().metric("gain_pct_seat0").has_value() && w->job().metric("gain_pct_seat1").has_value();
  }));
  const auto items = tab.choice_items("pf.stop_on");
  CHECK(items.size() == 3);
  if (items.size() == 3) CHECK(items[1] == tab.seat_name(0) + " gain (% pot)");
  CHECK(tab.locks_shown());
  auto rows = tab.lock_rows();
  const auto* locked = row_named(rows, "Locked");
  CHECK(locked && locked->value == "1 node: the root");
  const auto* gain = row_named(rows, "Gain");
  CHECK(gain && gain->value.find(tab.seat_name(other) + " ") != std::string::npos &&
        gain->value.find("% pot") != std::string::npos);
  CHECK(row_named(rows, tab.seat_name(actor) + " exploit") && row_named(rows, tab.seat_name(other) + " exploit"));

  // Stop on the unlocked seat's gain: one undo step; the target is in % pot.
  tab.set_choice("pf.stop_on", other + 1);
  CHECK(w->go_targets().target_seat == other && tab.choice("pf.stop_on") == other + 1);
  CHECK(tab.target_unit() == "% pot" && tab.target_label().starts_with(tab.seat_name(other) + "'s best-response gain"));
  CHECK(w->perform("edit.undo").ok());
  tab.sync();
  CHECK(w->go_targets().target_seat == -1 && tab.target_unit() == "mbb/hand");
  CHECK(w->perform("edit.redo").ok());
  tab.sync();
  CHECK(w->go_targets().target_seat == other);

  // Solve on against the lock: the big blind's gain falls, and it wins against the narrow pushes.
  w->document().update("More iterations", [](SpotDocument& d) { d.targets->max_iterations = 40; });
  CHECK(w->perform("solver.go").ok());
  CHECK(tick_until(*w, ui, 120, [&] { return w->job().state() == api::JobState::kFinished; }));
  const double ev_after = *w->job().metric("ev_seat" + std::to_string(other));
  CHECK(ev_after > ev_before);
  rows = tab.lock_rows();
  const auto* ex = row_named(rows, tab.seat_name(other) + " exploit");
  CHECK(ex && ex->value.starts_with("+") && ex->value.find("before the locks") != std::string::npos);
  CHECK(*w->job().metric("gain_pct_seat" + std::to_string(other)) < 1.0);
  CHECK(w->job().stats().gains.find("% pot") != std::string::npos);

  // Clearing keeps the values from before the first lock (the cleared profile still holds what the lock taught the
  // big blind); the section stays while a seat's gain is the stop metric.
  CHECK(w->clear_locks().ok());
  CHECK(w->locks_doc().empty() && w->locked_since_build());
  CHECK(w->unlocked_values() && w->unlocked_values()->iteration == 8);
  if (w->unlocked_values()) CHECK(w->unlocked_values()->ev[size_t(other)] == ev_before);
  const auto cleared = tab.lock_rows();
  CHECK(tab.locks_shown() && row_named(cleared, "Locked") && row_named(cleared, "Locked")->value == "no node");
  // The re-measure without locks: no gain. The chosen seat keeps its Stop on item, marked, and the target falls back
  // to the primary metric (JobCore stops on it), so the field's unit is the primary's.
  CHECK(tick_until(*w, ui, 30, [&] {
    return !w->job().metric("gain_pct_seat0") && !w->job().metric("gain_pct_seat1");
  }));
  const auto items2 = tab.choice_items("pf.stop_on");
  CHECK(items2.size() == 2 && tab.choice("pf.stop_on") == 1);
  if (items2.size() == 2) CHECK(items2[1] == tab.seat_name(other) + " gain (not reported)");
  CHECK(tab.target_unit() == "mbb/hand" && tab.target_label() == "Average positive regret (mbb/hand)");
  CHECK(tab.stop_metric().id == tab.metric().id);
  {
    const auto g2rows = tab.lock_rows();
    const auto* g2 = row_named(g2rows, "Gain");
    CHECK(g2 && g2->value == "reported once a lock is applied (this game is exact)");
  }

  // A second lock right after the Clear, without solving: the baseline is still the never-locked one (iteration 8),
  // not the values lock A's 32 iterations left the big blind with.
  std::printf("    BB value: before the locks %.2f, against the lock %.2f, after the Clear %.2f mbb/hand\n", ev_before,
              ev_after, *w->job().metric("ev_seat" + std::to_string(other)));
  CHECK(settled(*w, ui));
  const api::NodeView root2 = w->browser().snapshot()->node();
  NodeLockModel m2;
  CHECK(open_editor(m2, *w, root2));
  m2.click_class(class_index("Q2o"), false);
  m2.set_selection_to_action(engine_index_of(root2, api::ActionKind::kAllIn));
  m2.lock_selected();
  CHECK(w->apply_locks(m2.build_locks_json(), &root2).applied);
  CHECK(w->unlocked_values() && w->unlocked_values()->iteration == 8);
  if (w->unlocked_values()) CHECK(w->unlocked_values()->ev[size_t(other)] == ev_before);
  const auto ex2rows = tab.lock_rows();
  const auto* ex2 = row_named(ex2rows, tab.seat_name(other) + " exploit");
  CHECK(ex2 && ex2->value.find("at iteration 8)") != std::string::npos);
}

// Review fix: a baseline taken for an apply that locked nothing (a refused apply, a check that failed, conflicts the
// user cancelled) is dropped, so the next apply measures the values again; once a lock has held, nothing replaces
// the first baseline until a rebuild.
TEST(app_mc18_baseline_after_nothing_applied) {
  test::TempDir tmp("mc18f");
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
  Workspace* w = app.new_window(mccfr_doc("pf_2_10bb", true, 4));
  CHECK(w && solve(*w, ui));
  if (!w) return;
  // The lock window's Save takes the baseline before its check; the check fails (errors): the window drops it.
  w->remember_unlocked_values();
  CHECK(w->unlocked_values() && w->unlocked_values()->iteration == 4);
  w->forget_unapplied_unlocked_values();
  CHECK(!w->unlocked_values());
  // A refused apply (a document that does not parse) drops it too.
  const api::LockResult bad = w->apply_locks("{");
  CHECK(!bad.applied && !w->unlocked_values() && !w->locked_since_build());

  // Solve on unlocked; the next apply measures the values at the new iteration (the measurement's own iteration).
  w->document().update("More iterations", [](SpotDocument& d) { d.targets->max_iterations = 12; });
  CHECK(w->perform("solver.go").ok());
  CHECK(tick_until(*w, ui, 120, [&] { return w->job().state() == api::JobState::kFinished; }) && settled(*w, ui));
  const auto measured_at = w->job().metric_iteration("ev_seat0");
  CHECK(measured_at && *measured_at == 12);
  const api::NodeView root = w->browser().snapshot()->node();
  NodeLockModel m;
  CHECK(open_editor(m, *w, root));
  m.click_class(class_index("AA"), false);
  m.set_selection_to_action(engine_index_of(root, api::ActionKind::kAllIn));
  m.lock_selected();
  CHECK(w->apply_locks(m.build_locks_json(), &root).applied);
  CHECK(w->locked_since_build() && w->unlocked_values() && measured_at &&
        w->unlocked_values()->iteration == *measured_at);
  // A lock has held: a failed check no longer drops the baseline, nor does a Clear.
  w->forget_unapplied_unlocked_values();
  CHECK(w->unlocked_values().has_value());
  CHECK(w->clear_locks().ok());
  w->forget_unapplied_unlocked_values();
  CHECK(w->unlocked_values().has_value());
  // A rebuild starts over: no baseline, no lock since the build.
  Outcome o = w->perform("tree.build");
  if (o.kind == Outcome::Kind::kPrompt) o = w->answer(Answer::kDiscard);
  CHECK(o.ok());
  CHECK(tick_until(*w, ui, 60, [&] { return w->job().state() == api::JobState::kReady; }));
  CHECK(!w->unlocked_values() && !w->locked_since_build());
}

// Review fix: outside exact games (sampled values, no gains) Stop on offers only the primary metric, the Gain row
// says the gains need an exact game, and the exploit's value is a sampled estimate ("≈"). A seat chosen in the
// document (a file, an earlier exact build) keeps its item, marked "not reported", and the target stays in the
// primary metric's unit.
TEST(app_mc18_sampled_game_stop_on_and_estimate) {
  test::TempDir tmp("mc18g");
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
  Workspace* w = app.new_window(mccfr_doc("pf_3_10bb", false, 2));
  CHECK(w && solve(*w, ui));
  if (!w) return;
  CHECK(w->job().metric("ev_seat0") && !w->job().metric("nashconv_mbb"));
  PreflopTabModel tab(*w);
  CHECK(!tab.exact_values());
  const api::NodeView root = w->browser().snapshot()->node();
  NodeLockModel m;
  CHECK(open_editor(m, *w, root));
  const int push_row = display_index_of(m, api::ActionKind::kAllIn);
  CHECK(push_row >= 0 && m.move_slider(push_row, 30.0));
  m.lock_all();
  CHECK(w->apply_locks(m.build_locks_json(), &root).applied && w->unlocked_values());
  CHECK(settled(*w, ui));
  CHECK(tab.choice_items("pf.stop_on").size() == 1 && tab.stop_on_seats().empty());
  const auto rows = tab.lock_rows();
  const auto* gain = row_named(rows, "Gain");
  CHECK(gain && gain->value.find("need an exact game") != std::string::npos);
  const auto* ex = row_named(rows, tab.seat_name(0) + " exploit");
  CHECK(ex && ex->value.starts_with("≈ ") && ex->value.find("sampled estimates") != std::string::npos);
  // A seat chosen in the document: its item stays, marked; the target is the primary metric's.
  const api::Targets cur = w->go_targets();
  w->document().update("Stop on seat 2", [&](SpotDocument& d) {
    api::Targets t = d.targets.value_or(cur);
    t.target_seat = 2;
    d.targets = t;
  });
  tab.sync();
  const auto items = tab.choice_items("pf.stop_on");
  CHECK(items.size() == 2 && tab.choice("pf.stop_on") == 1);
  if (items.size() == 2) CHECK(items[1] == tab.seat_name(2) + " gain (not reported)");
  CHECK(tab.target_unit() == "mbb/hand" && tab.target_label() == "Average positive regret (mbb/hand)");
  tab.set_choice("pf.stop_on", 0);
  CHECK(w->go_targets().target_seat == -1 && tab.choice_items("pf.stop_on").size() == 1);
}

// The locks through Save (Full), an opened file (read-only, Solution::locks_json), Save As and Continue Solving.
TEST(app_mc18_locks_save_open_and_continue) {
  test::TempDir tmp("mc18e");
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
  Workspace* w = app.new_window(mccfr_doc("pf_2_10bb", true, 4));
  CHECK(w && solve(*w, ui));
  if (!w) return;
  const api::NodeView root = w->browser().snapshot()->node();
  NodeLockModel m;
  CHECK(open_editor(m, *w, root));
  const int aa = class_index("AA"), q2o = class_index("Q2o");
  m.click_class(q2o, false);
  m.set_selection_to_action(engine_index_of(root, api::ActionKind::kAllIn));
  m.click_class(aa, true);
  m.lock_selected();
  CHECK(w->apply_locks(m.build_locks_json(), &root).applied);
  const std::vector<int> classes = {aa, q2o};
  std::vector<int> sorted = classes;
  std::sort(sorted.begin(), sorted.end());
  const std::string kept = w->locks_json();
  CHECK(!kept.empty());

  const fs::path full = tmp / "mc18_locked.isol";
  CHECK(w->perform_save_solution(api::SaveMode::kFull).kind == Outcome::Kind::kNeedsPath);
  CHECK(w->save_to(full).ok());
  CHECK(tick_until(*w, ui, 60, [&] { return !w->saving_solution() && fs::exists(full); }));

  // Opened: the file's locks, read-only where they hold; closed elsewhere.
  api::Status err;
  Workspace* b = app.open(full, &err);
  CHECK(b && b->browse_mode() && b->preflop());
  if (!b) return;
  CHECK(tick_until(*b, ui, 60, [&] { return b->loader().phase() == SolutionLoader::Phase::kOpen; }) && settled(*b, ui));
  CHECK(b->locks_json() == kept && !b->locks_doc().empty());
  const api::NodeView& br = b->browser().snapshot()->node();
  CHECK(!br.flags.locks);
  const Workspace::NodeLockAccess ba = b->node_lock_access(br);
  CHECK(ba.enabled && !ba.editable && ba.reason.find("opened solution files") != std::string::npos);
  NodeLockModel ro;
  CHECK(open_editor(ro, *b, br));
  CHECK(ro.read_only() && !ro.can_edit() && ro.locked_classes() == sorted);
  {  // the file's root plays the lock: Q2o always all-in
    const int allin = engine_index_of(br, api::ActionKind::kAllIn);
    for (int i = 0; i < class_table()[size_t(q2o)].count; ++i)
      CHECK(br.strategy[size_t(allin) * N + size_t(class_table()[size_t(q2o)].combos[size_t(i)])] > 0.999f);
  }
  PreflopTabModel btab(*b);
  const auto brows = btab.lock_rows();
  CHECK(row_named(brows, "Locked") && row_named(brows, "Locked")->value.find("read-only") != std::string::npos);
  CHECK(!row_named(brows, "Gain"));
  // A node the locks do not touch: nothing to show.
  const std::string push = root.header.actions[size_t(engine_index_of(root, api::ActionKind::kAllIn))].token;
  CHECK(go_to(*b, ui, push));
  CHECK(!b->node_lock_access(b->browser().snapshot()->node()).enabled);
  CHECK(go_to(*b, ui, "-"));

  // Save As (Standard) of the opened file keeps the section.
  const fs::path copy = tmp / "mc18_copy.isol";
  CHECK(b->perform_save_solution(api::SaveMode::kStandard).kind == Outcome::Kind::kNeedsPath);
  CHECK(b->save_to(copy).ok());
  CHECK(tick_until(*b, ui, 60, [&] { return !b->loader().saving() && fs::exists(copy); }));
  {
    api::Status st;
    api::Solution* s = api::solution_open(copy.string(), api::kLoadDefault, st);
    CHECK(s && st.ok());
    if (s) {
      CHECK(s->locks_json() == kept);
      gs_api_solution_release(s);
    }
  }

  // Continue Solving of the Full file, opened again (the first window, which now shows the Standard copy, is
  // closed): the locks hold again on the live job, editable; the values from before them are unknown.
  app.close_window(b);
  api::Status cst;
  Workspace* c = app.open(full, &cst);
  CHECK(c && cst.ok());
  if (!c) {
    std::fprintf(stderr, "  open: %s\n", cst.message.c_str());
    return;
  }
  CHECK(tick_until(*c, ui, 60, [&] { return c->loader().phase() == SolutionLoader::Phase::kOpen; }) && settled(*c, ui));
  CHECK(c->can_continue_solution());
  const Outcome co = c->continue_solution();
  CHECK(co.ok());
  if (!co.ok()) {
    std::fprintf(stderr, "  continue: %s\n", co.status.message.c_str());
    return;
  }
  CHECK(tick_until(*c, ui, 60, [&] { return c->job().state() == api::JobState::kReady; }) && settled(*c, ui));
  CHECK(!c->browse_mode() && c->job().engine_id() == "nlhe_mccfr");
  if (!c->browser().snapshot()) return;
  CHECK(!c->locks_doc().empty() && c->locks_json() == kept);
  const api::NodeView& cr = c->browser().snapshot()->node();
  const Workspace::NodeLockAccess ca = c->node_lock_access(cr);
  CHECK(ca.enabled && ca.editable);
  CHECK(summarize_node_locks(c->locks_doc(), cr).locked_classes == sorted);
  CHECK(!c->unlocked_values());
  PreflopTabModel ctab(*c);
  const auto crows = ctab.lock_rows();
  const auto* ex = row_named(crows, "Exploit value");
  CHECK(ex && ex->value.starts_with("unknown"));
}

// Three-way exact gains in the app (gain_pct_seat2) and Stop on a third seat's gain: three-handed 10bb push / fold
// on nlhe_mccfr with the exact options. The seat that acts after the first seat folds is locked (30 % pushes), so
// seat 2 (the first to act) is unlocked; Stop on lists all three seats, and the job stops on seat 2's gain (its
// trace records the stop metric). Skipped without the three-way table (threeway_tables_dir).
TEST(app_mc18_three_way_exact_gains_and_stop_on) {
  const fs::path eq = threeway_tables_dir();
  if (eq.empty()) {
    std::printf("    skipped: no threeway.gseq (set GPUSOLVER_EQUITY_DIR to a directory holding it)\n");
    return;
  }
  test::TempDir tmp("mc18h");
  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
  Workspace* w = app.new_window(mccfr_doc("pf_3_10bb", true, 8, eq.string()));
  CHECK(w && w->seat_count() == 3);
  if (!w) return;
  CHECK(solve(*w, ui));
  CHECK(w->job().metric("nashconv_mbb") && w->job().metric("ev_seat2") && !w->job().metric("gain_pct_seat2"));
  PreflopTabModel tab(*w);
  CHECK(tab.exact_values() && tab.choice_items("pf.stop_on").size() == 1);

  const int first = w->browser().snapshot()->node().header.actor;
  CHECK(go_to(*w, ui, "F"));
  const api::NodeView node = w->browser().snapshot()->node();
  const int locked = node.header.actor;
  CHECK(locked != first && node.flags.locks);
  const int target = locked != 2 ? 2 : first;
  CHECK(target == 2);  // engine order SB, BB, BTN: the button acts first and stays unlocked
  NodeLockModel m;
  CHECK(open_editor(m, *w, node));
  const int push_row = display_index_of(m, api::ActionKind::kAllIn);
  CHECK(push_row >= 0 && m.move_slider(push_row, 30.0));
  m.lock_all();
  CHECK(w->apply_locks(m.build_locks_json(), &node).applied && w->unlocked_values());
  CHECK(tick_until(*w, ui, 60, [&] {
    return w->job().metric("gain_pct_seat0") && w->job().metric("gain_pct_seat1") && w->job().metric("gain_pct_seat2");
  }));
  const auto rows = tab.lock_rows();
  const auto* gain = row_named(rows, "Gain");
  CHECK(gain);
  if (gain)
    for (int s = 0; s < 3; ++s) CHECK(gain->value.find(tab.seat_name(s) + " ") != std::string::npos);
  for (int s = 0; s < 3; ++s) {
    const auto* ex = row_named(rows, tab.seat_name(s) + " exploit");
    CHECK(ex && !ex->value.starts_with("≈") && ex->value.find("at iteration 8)") != std::string::npos);
  }

  // Stop on seat 2's gain: the fourth item.
  const auto items = tab.choice_items("pf.stop_on");
  CHECK(items.size() == 4);
  if (items.size() == 4) CHECK(items[3] == tab.seat_name(2) + " gain (% pot)");
  tab.set_choice("pf.stop_on", 3);
  CHECK(w->go_targets().target_seat == 2 && tab.choice("pf.stop_on") == 3);
  CHECK(tab.target_unit() == "% pot" && tab.target_label().starts_with(tab.seat_name(2) + "'s best-response gain"));
  const double g2 = *w->job().metric("gain_pct_seat2");
  const double goal = 2 * g2 + 0.5;  // % pot: above the gain now, so the first measure of the run stops it
  w->document().update("Stop on the gain", [&](SpotDocument& d) {
    d.targets->target_metric = goal;
    d.targets->max_iterations = 408;
  });
  CHECK(w->perform("solver.go").ok());
  CHECK(tick_until(*w, ui, 300, [&] { return w->job().state() == api::JobState::kFinished; }));
  const api::Progress& p = w->job().progress();
  const auto g = w->job().metric("gain_pct_seat2");
  std::printf("    stopped at %u (%s); seat 2 gain %.3g %% pot (target %.3g)\n", p.iteration, p.stop_reason.c_str(),
              g ? *g : -1.0, goal);
  CHECK(p.stop_reason == "accuracy reached" && p.iteration < 408u);
  CHECK(g && *g <= goal);
  // JobCore stopped on seat 2's gain: the trace records the stop metric's value at each measure.
  CHECK(!p.trace_value.empty() && g && std::fabs(double(p.trace_value.back()) - *g) <= 1e-4 * std::max(1.0, *g));
}
