// MC7: the gate's preflop browser checks (iSolver --gate; docs/design/mc7.md §5). A new window from the default
// preflop preset runs on the synthetic preflop engine (nlhe_mccfr_stub, the HU stub's preflop partner): the setup
// tab, a preset click with Undo, an invalid size blocking Build, Build and Go by pointer, then the Browser's
// spot selector (seat chips, a chip click, Spots ▾ and a spot), the absence of legacy-format node ids and the metric's unit.
// Controls are clicked through the window's input path at their probed rectangles (TreeState.control-probes).
#include "gate_mc7.hpp"

#include <memory>

#include "app.hpp"
#include "app/preflop.hpp"
#include "document.hpp"
#include "preflop_tab.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace {

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{x - 3, y - 3}));  // enter, then aim
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();  // no hover left behind: a tooltip popup would catch the next click there
}

struct MC7 {
  GateHooks h;
  Document* P = nullptr;
  bool ok = true;
  std::string why;
  int spot_row = -1;  // the Spots row clicked (headers included)
  float last_y = -2;  // the Build button's probed top at the previous tick
  bool build_by_command = false;

  bool gone() const { return !P || !alive(); }  // never opened, or closed (an auto-quit)
  // A step that finds the window gone records a failure (mc7-open already did when none opened), so a window
  // that vanishes cannot pass the gate with fewer PASS lines.
  bool lost(const std::string& step) {
    if (!gone()) return false;
    h.record(step, false,
             P ? "the preflop window closed before this step" : "no preflop window (see mc7-open)");
    return true;
  }
  bool alive() const {
    for (auto* d : h.app->documents())
      if (d == P) return true;
    return false;
  }
  slint::Window& win() { return P->window()->window(); }
  const TreeState& ts() { return P->window()->global<TreeState>(); }
  const PreflopState& ps() { return P->window()->global<PreflopState>(); }
  PreflopTabController* pf() { return P->preflop_tab(); }
  gs::app::Workspace& ws() { return *P->workspace(); }
  TreeProbeRect probe(int slot) { return tree_probe_rect(ts(), slot); }
  // Probes report while the window renders; a window the system does not redraw on its own (covered, or
  // between frames under load) gets one rendered snapshot first.
  void render() { h.grab(win(), 990); }
  bool click_slot(int slot) {
    render();
    const TreeProbeRect r = probe(slot);
    if (r.x < 0) return false;
    click(win(), r.cx(), r.cy());
    return true;
  }
  std::string field(int i) {
    const auto m = ts().get_fields();
    const auto r = m ? m->row_data(size_t(i)) : std::nullopt;
    return r ? std::string(r->text) : std::string("?");
  }
  bool field_error(int i) {
    const auto m = ts().get_fields();
    const auto r = m ? m->row_data(size_t(i)) : std::nullopt;
    return !r || r->state == 3;
  }
  template <class T>
  static size_t rows(const std::shared_ptr<slint::Model<T>>& m) { return m ? m->row_count() : 0; }
  void need(bool c, const std::string& what) {
    if (!c) {
      ok = false;
      why += (why.empty() ? "" : "; ") + what;
    }
  }
  void start() {
    ok = true;
    why.clear();
  }
  std::string verdict(const std::string& detail) { return ok ? detail : "wrong: " + why + " (" + detail + ")"; }
  std::string chips() {
    std::string t;
    const auto m = ps().get_chips();
    for (size_t i = 0; m && i < m->row_count(); ++i)
      if (const auto c = m->row_data(i))
        t += (t.empty() ? "" : " ") + std::string(c->position) + "[" + std::to_string(c->state) +
             (c->selected ? "*" : "") + (c->action.empty() ? "" : ":" + std::string(c->action)) + "]";
    return t;
  }
};

}  // namespace

void add_mc7_steps(const GateHooks& hooks) {
  auto u = std::make_shared<MC7>();
  u->h = hooks;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };

  add("mc7-open", [u] {
    u->h.clear_events();
    u->P = u->h.app->new_preflop("6max_100bb");
    if (!u->P) {
      u->h.record("mc7-open", false, "File ▸ New from Template ▸ Preflop: 6-max 100bb opened no window");
      return true;
    }
    u->win().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    return true;
  });
  // The setup tab: the preflop controller in place of the HU tree tab, presets, fields, rules, the unit.
  add("mc7-setup", [u] {
    if (u->lost("mc7-setup")) return true;
    if (u->h.waited() < 3) return false;
    u->start();
    auto& ws = u->ws();
    u->need(u->pf() && !u->P->tree_tab(), "the preflop tab controller, no HU tree tab");
    u->need(ws.preflop() && ws.seat_count() == 6 && ws.tab() == gs::app::Tab::kTree, "a 6-seat preflop spot on Tab 1");
    u->need(ws.engine_id() == "nlhe_mccfr_stub", "the preflop stub engine (" + ws.engine_id() + ")");
    const auto tabs = u->P->window()->get_tabs();
    bool titled = false;
    for (size_t i = 0; tabs && i < tabs->row_count(); ++i)
      titled |= tabs->row_data(i)->title == "Preflop Setup and Calculations";
    u->need(titled, "the tab reads Preflop Setup and Calculations");
    u->need(MC7::rows(u->ps().get_presets()) == gs::app::preflop_presets().size() && u->ps().get_preset_selected() == 0,
            "every preset listed, the default selected");
    u->need(u->field(gs::app::PreflopTabModel::kStack) == "100" && u->field(gs::app::PreflopTabModel::kOpen) == "2.5bb",
            "stack 100, open 2.5bb");
    u->need(MC7::rows(u->ps().get_rule_lines()) == 7, "seven rule lines");
    u->need(u->ps().get_target_unit() == "mbb/hand", "targets in mbb/hand");
    u->need(u->probe(pf_slot::kBuild).x >= 0 && u->probe(pf_slot::kPreset0).x >= 0, "Build and presets on screen");
    u->h.record("mc7-setup", u->ok,
                u->verdict(std::to_string(MC7::rows(u->ps().get_presets())) + " presets; seats '" +
                           std::string(u->ps().get_seats_line()) + "'; engine " + ws.engine_id()));
    u->h.shot(u->win(), "mc7_setup.png");
    // A preset by pointer: heads-up push / fold 10bb (row 3).
    u->click_slot(pf_slot::kPreset0 + 3);
    return true;
  });
  add("mc7-preset", [u] {
    if (u->lost("mc7-preset")) return true;
    if (u->h.waited() < 2) return false;
    u->start();
    const auto& set = u->pf()->model().setup();
    u->need(u->h.saw("pf-preset:pf_2_10bb"), "the click reached the preset");
    u->need(set.seats == 2 && set.profile == gs::app::PreflopProfile::kPushFold && set.stack_bb == 10,
            "a heads-up push / fold 10bb spot");
    u->need(u->ps().get_preset_selected() == 3 && u->ps().get_profile() == 1, "the preset marked, push / fold shown");
    u->need(u->P->menus().title("edit.undo") == "Undo Load Preset Heads-up push/fold 10bb, rake-free",
            "one undo step (" + u->P->menus().title("edit.undo") + ")");
    u->h.shot(u->win(), "mc7_preset_pushfold.png");
    const std::string title = set.title();
    u->P->command("edit.undo");
    u->h.record("mc7-preset", u->ok, u->verdict("row 3 -> " + title));
    return true;
  });
  // An invalid size blocks Build with its reason; fixing it unblocks. Max iterations for a short stub solve.
  add("mc7-invalid-size", [u] {
    if (u->lost("mc7-invalid-size")) return true;
    if (u->h.waited() < 1) return false;
    u->start();
    const auto& set = u->pf()->model().setup();
    u->need(set.seats == 6 && u->ps().get_preset_selected() == 0, "Undo restored the 6-max preset");
    u->ts().invoke_field_edited(gs::app::PreflopTabModel::kOpen, "big");
    u->ts().invoke_field_done(gs::app::PreflopTabModel::kOpen);
    const bool blocked = !u->P->window()->get_can_build() && std::string(u->ts().get_blocked_text()).starts_with("Fix: Open");
    u->need(blocked, "Build blocked: '" + std::string(u->ts().get_blocked_text()) + "'");
    u->h.shot(u->win(), "mc7_invalid_size.png");
    u->ts().invoke_field_edited(gs::app::PreflopTabModel::kOpen, "2.5bb");
    u->ts().invoke_field_done(gs::app::PreflopTabModel::kOpen);
    // The committed text is what the field shows (a commit pushes it to the view): not the rejected draft.
    u->need(u->field(gs::app::PreflopTabModel::kOpen) == "2.5bb" &&
                !u->field_error(gs::app::PreflopTabModel::kOpen),
            "the Open field shows 2.5bb (" + u->field(gs::app::PreflopTabModel::kOpen) + ")");
    u->ts().invoke_field_edited(gs::app::PreflopTabModel::kMaxIterations, "300");
    u->ts().invoke_field_done(gs::app::PreflopTabModel::kMaxIterations);
    u->need(u->P->window()->get_can_build() && u->ws().go_targets().max_iterations == 300, "fixed; 300 iterations");
    u->h.record("mc7-invalid-size", u->ok, u->verdict("Open 'big' blocks Build; '2.5bb' unblocks it"));
    return true;
  });
  add("mc7-build-click", [u] {
    if (u->lost("mc7-build-click")) return true;
    // The fixed field's message went away and the button row moved down: click once its probed rectangle
    // has been the same for two ticks (a probe reports when the window lays out again).
    u->render();
    const TreeProbeRect r = u->probe(pf_slot::kBuild);
    const bool settled = r.x >= 0 && r.y == u->last_y && u->h.waited() >= 3;
    u->last_y = r.y;
    if (!settled && u->h.waited() < 30) return false;
    u->h.clear_events();
    u->h.info("mc7-build-click", "Build at " + std::to_string(int(r.cx())) + "," + std::to_string(int(r.cy())) +
                                     ", can-build " + (u->P->window()->get_can_build() ? "yes" : "no"));
    u->h.shot(u->win(), "mc7_before_build.png");
    u->click_slot(pf_slot::kBuild);
    return true;
  });
  add("mc7-build", [u] {
    if (u->lost("mc7-build")) return true;
    const auto st = u->ws().job().state();
    // One more click at the freshly probed rectangle when the first ran nothing (a probe that reported the
    // layout before the fixed field's message went away; seen at load ~14 on the Mac).
    if (st == gs::api::JobState::kEmpty && !u->h.saw("command:tree.build") && u->h.waited() == 5) {
      u->h.info("mc7-build-reclick", "Build at " + std::to_string(int(u->probe(pf_slot::kBuild).cy())));
      u->click_slot(pf_slot::kBuild);
    }
    if (st == gs::api::JobState::kEmpty && !u->h.saw("command:tree.build") && u->h.waited() >= 15) {
      // The click did not reach the button: say what the window showed, then build through the command so the
      // browser steps still run.
      u->h.record("mc7-build", false,
                  "the click on Build tree ran no command (can-build " +
                      std::string(u->P->window()->get_can_build() ? "yes" : "no") + ", blocked '" +
                      std::string(u->ts().get_blocked_text()) + "', status '" +
                      std::string(u->P->window()->get_status_message()) + "')");
      u->P->command("tree.build");
      u->build_by_command = true;
      return true;
    }
    if (st != gs::api::JobState::kReady) return false;
    if (!u->build_by_command)
      u->h.record("mc7-build", u->h.saw("command:tree.build") && u->ws().job().engine_id() == "nlhe_mccfr_stub",
                  "Build tree by pointer -> Ready on " + u->ws().job().engine_id());
    return true;
  }, 200);
  add("mc7-build-ready", [u] {
    if (u->lost("mc7-build-ready")) return true;
    return u->ws().job().state() == gs::api::JobState::kReady;
  }, 200);
  add("mc7-go-click", [u] {
    if (u->lost("mc7-go-click")) return true;
    if (u->h.waited() < 2) return false;
    u->click_slot(pf_slot::kGo);
    return true;
  });
  add("mc7-go", [u] {
    if (u->lost("mc7-go")) return true;
    const auto st = u->ws().job().state();
    if (st != gs::api::JobState::kFinished) return false;
    u->start();
    const auto s = u->ws().job().stats();
    u->need(s.primary.find("mbb/hand") != std::string::npos, "the metric in mbb/hand");
    u->need(std::string(u->P->window()->get_readout_text()).find("mbb/hand") != std::string::npos, "the readout in mbb/hand");
    u->need(std::string(u->ps().get_metric_text()).ends_with(" mbb/hand") &&
                std::string(u->ps().get_metric_detail()).starts_with("average positive regret"),
            "the big metric line ('" + std::string(u->ps().get_metric_text()) + "', '" +
                std::string(u->ps().get_metric_detail()) + "')");
    u->h.record("mc7-go", u->ok, u->verdict("Go -> finished: " + s.primary_label + " " + s.primary + ", readout '" +
                                            std::string(u->P->window()->get_readout_text()) + "'"));
    u->h.shot(u->win(), "mc7_solved_setup.png");
    u->P->command("view.tab.browser");
    return true;
  }, 600);
  // The spot selector: six chips in action order, UTG to act and shown, no legacy-format node ids.
  add("mc7-selector", [u] {
    if (u->lost("mc7-selector")) return true;
    if (u->P->browser().loading() || !u->P->browser().snapshot() || u->h.waited() < 3) return false;
    u->start();
    const auto c = u->ps().get_chips();
    u->need(u->ps().get_active() && MC7::rows(c) == 6, "six chips");
    u->need(c && c->row_data(0)->position == "UTG" && c->row_data(0)->state == 1 && c->row_data(0)->selected &&
                c->row_data(5)->position == "BB",
            "UTG first, to act and shown; BB last");
    u->need(u->probe(pf_slot::kChip0).x >= 0 && u->probe(pf_slot::kSpots).x >= 0, "chips and Spots ▾ on screen");
    const auto boxes = u->P->browser().line_boxes();
    bool pio = false;
    for (const auto& b : boxes) pio |= !b.pio_id.empty();
    u->need(!pio && u->P->browser().node_id(gs::app::NodeIdForm::kPio) == "-", "no legacy-format node ids");
    u->h.record("mc7-selector", u->ok, u->verdict(u->chips() + "; " + std::string(u->ps().get_state_text())));
    u->h.shot(u->win(), "mc7_browser_root.png");
    u->click_slot(pf_slot::kChip0 + 3);  // BTN: its range at this node
    return true;
  }, 200);
  add("mc7-chip", [u] {
    if (u->lost("mc7-chip")) return true;
    if (u->h.waited() < 2) return false;
    u->start();
    const auto& v = u->P->browser().view();
    u->need(u->h.saw("pf-seat:BTN") && u->h.saw("command:view.data:range:5"), "the chip ran view.data:range:5");
    u->need(v.grid.kind == gs::app::GridSelection::Kind::kSeat && v.grid.seat == 5 && v.mode == gs::app::ViewMode::kRange,
            "the grid shows BTN's range");
    const auto c = u->ps().get_chips();
    u->need(c && c->row_data(3)->selected && !c->row_data(0)->selected, "the BTN chip marked");
    u->h.record("mc7-chip", u->ok, u->verdict(u->chips()));
    u->h.shot(u->win(), "mc7_chip_btn_range.png");
    u->click_slot(pf_slot::kChip0);  // back to the actor's strategy
    return true;
  });
  add("mc7-spots-open", [u] {
    if (u->lost("mc7-spots-open")) return true;
    if (u->h.waited() < 2) return false;
    u->need(u->P->browser().view().mode == gs::app::ViewMode::kStrategy, "the actor's chip shows the strategy");
    u->click_slot(pf_slot::kSpots);
    return true;
  });
  add("mc7-spots", [u] {
    if (u->lost("mc7-spots")) return true;
    if (!u->pf()->spots_ready() || u->h.waited() < 2) return false;
    u->start();
    const auto& sp = u->pf()->spots();
    int row = 0, found = -1;
    std::string group;
    for (const auto& e : sp) {
      if (e.group != group) group = e.group, ++row;
      if (e.title == "BTN vs CO open") found = row;
      ++row;
    }
    u->spot_row = found;
    // The rows report their rectangles when the list lays out: wait for the one to click.
    u->render();
    if (found >= 0 && found < 60 && u->probe(pf_slot::kSpot0 + found).x < 0 && u->h.waited() < 30) return false;
    u->need(u->ps().get_spots_open() && !sp.empty() && found >= 0, "the list with BTN vs CO open");
    u->need(found >= 0 && found < 60 && u->probe(pf_slot::kSpot0 + found).x >= 0, "its row on screen");
    u->h.record("mc7-spots", u->ok, u->verdict(std::to_string(sp.size()) + " spots; BTN vs CO open at row " +
                                               std::to_string(found)));
    u->h.shot(u->win(), "mc7_spots.png");
    if (found >= 0) u->click_slot(pf_slot::kSpot0 + found);
    return true;
  }, 300);
  add("mc7-spot", [u] {
    if (u->lost("mc7-spot")) return true;
    if (u->P->browser().loading() || !u->P->browser().snapshot() || u->h.waited() < 2) return false;
    u->start();
    const auto* s = u->P->browser().snapshot();
    u->need(s->node().header.path == "F/F/R250", "at F/F/R250 (" + s->node().header.path + ")");
    u->need(!u->ps().get_spots_open(), "the list closed");
    const auto c = u->ps().get_chips();
    u->need(c && c->row_data(0)->state == 3 && c->row_data(1)->state == 3 && c->row_data(2)->action == "Raise 2.5" &&
                c->row_data(3)->state == 1,
            "UTG, HJ folded; CO raised 2.5; BTN to act");
    u->h.record("mc7-spot", u->ok, u->verdict(u->chips() + "; " + std::string(u->ps().get_summary())));
    u->h.shot(u->win(), "mc7_spot_btn_vs_co.png");
    u->P->command("file.close");
    return true;
  });
  add("mc7-close", [u] {
    if (!u->P) return true;
    if (auto* c = u->h.app->confirm_dialog(); c && (*c)->window().is_visible()) {
      u->h.app->answer_confirm(DialogChoice::kDestructive);
      return false;
    }
    if (u->alive()) return false;
    u->h.record("mc7-close", true, "the preflop window closed");
    u->P = nullptr;
    // The first document is the key window again, as the later steps expect (the closed window and its
    // confirmation question had been key).
    if (u->h.doc) u->h.doc->window()->show();
    return true;
  }, 120);
  add("mc7-settle", [u] { return u->h.waited() >= 3; });
}

}  // namespace isolver
