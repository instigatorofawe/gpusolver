// MC7: the gate's preflop browser checks (iSolver --gate; docs/design/mc7.md §5). A new window from the default
// preflop preset runs on the synthetic preflop engine (nlhe_mccfr_stub, the HU stub's preflop partner): the setup
// tab, a preset click with Undo, an invalid size blocking Build, Build and Go by pointer, then the Browser's
// spot selector (seat chips, a chip click, Spots ▾ and a spot), the absence of legacy-format node ids and the metric's unit.
// Controls are clicked through the window's input path at their probed rectangles (TreeState.control-probes).
#include "gate_mc7.hpp"

#include <atomic>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <thread>

#include "app.hpp"
#include "app/preflop.hpp"
#include "app/cards.hpp"
#include "app/live_seats.hpp"
#include "app/spot_document.hpp"
#include "document.hpp"
#include "gsol/gsol.hpp"  // UA1: the gate's missing-abstraction copy (a header rewrite, as the engine tests do)
#include "gsol/json.hpp"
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

int pushfold_row() {  // the heads-up push / fold 10bb preset's row (presets are listed in order)
  const auto& p = gs::app::preflop_presets();
  for (size_t i = 0; i < p.size(); ++i)
    if (p[i].key == "pf_2_10bb") return int(i);
  return -1;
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
    u->need(MC7::rows(u->ps().get_rule_lines()) == 11, "eleven rule lines (MC20b's sizes)");
    u->need(u->ps().get_target_unit() == "mbb/hand", "targets in mbb/hand");
    u->need(u->probe(pf_slot::kBuild).x >= 0 && u->probe(pf_slot::kPreset0).x >= 0, "Build and presets on screen");
    u->h.record("mc7-setup", u->ok,
                u->verdict(std::to_string(MC7::rows(u->ps().get_presets())) + " presets; seats '" +
                           std::string(u->ps().get_seats_line()) + "'; engine " + ws.engine_id()));
    u->h.shot(u->win(), "mc7_setup.png");
    // A preset by pointer: heads-up push / fold 10bb (its row in the list).
    u->click_slot(pf_slot::kPreset0 + pushfold_row());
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
    u->need(u->ps().get_preset_selected() == pushfold_row() && u->ps().get_profile() == 1,
            "the preset marked, push / fold shown");
    u->need(u->P->menus().title("edit.undo") == "Undo Load Preset Heads-up push/fold 10bb, rake-free",
            "one undo step (" + u->P->menus().title("edit.undo") + ")");
    u->h.shot(u->win(), "mc7_preset_pushfold.png");
    const std::string title = set.title();
    u->P->command("edit.undo");
    u->h.record("mc7-preset", u->ok, u->verdict("row " + std::to_string(pushfold_row()) + " -> " + title));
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

namespace {

// One iteration of `spot_file` (a gs.spotdoc/2 example) with its own engine and `extra` merged into its options,
// saved Standard to `out`. Empty on success, else what failed. Blocking (a fraction of a second).
std::string make_solution(const std::filesystem::path& spot_file, const nlohmann::json& extra,
                          const std::filesystem::path& out,
                          const std::function<void(nlohmann::json&)>& edit = {}) {
  namespace api = gs::api;
  api::Status st;
  const auto doc = gs::app::load_spot_document(spot_file, &st);
  if (!doc || !doc->engine) return spot_file.filename().string() + ": " + (st.ok() ? "no engine block" : st.message);
  nlohmann::json o = nlohmann::json::parse(doc->engine->options_json, nullptr, false);
  if (!o.is_object()) o = nlohmann::json::object();
  o.update(extra);
  api::EngineOptions eo;
  eo.engine_id = doc->engine->engine_id;
  eo.engine_json = o.dump();
  gs::app::JobRef job(api::job_create(eo.engine_id, st), gs_api_job_release);
  if (!job) return eo.engine_id + ": " + st.message;
  auto wait_for = [&](std::initializer_list<api::JobState> want) {
    api::Progress p = job->progress(0);
    for (int i = 0; i < 600; ++i) {
      for (auto w : want)
        if (p.state == w) return p;
      if (p.state == api::JobState::kFailed) return p;
      p = job->wait_progress(p.seq, 100, 0);
    }
    return p;
  };
  std::string spot = doc->spot_json;
  if (edit) {  // UA1: a smaller tree for the gate
    nlohmann::json s = nlohmann::json::parse(spot);
    edit(s);
    spot = s.dump();
  }
  if (st = job->build(spot, eo); !st.ok()) return "build: " + st.message;
  api::Progress p = wait_for({api::JobState::kReady});
  if (p.state != api::JobState::kReady) return "build: " + p.error.message;
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 1;
  if (st = job->go(t); !st.ok()) return "go: " + st.message;
  p = wait_for({api::JobState::kFinished, api::JobState::kStopped});
  if (p.state != api::JobState::kFinished && p.state != api::JobState::kStopped) return "go: " + p.error.message;
  const api::SaveResult r = job->save(out.string(), api::SaveMode::kStandard);
  return r.status.ok() ? std::string() : "save: " + r.status.message;
}

}  // namespace

std::string make_gate_solution(const std::filesystem::path& spot_file, const nlohmann::json& extra,
                               const std::filesystem::path& out, const std::function<void(nlohmann::json&)>& edit) {
  return make_solution(spot_file, extra, out, edit);
}

namespace {

struct MC7b {
  MC7 m;
  std::filesystem::path six, bp;
  struct Made {  // shared with the maker thread, which never holds the MC7b itself
    std::atomic<bool> done{false};
    std::string error;  // written before done
  };
  std::shared_ptr<Made> made = std::make_shared<Made>();
  std::string make_error;
  std::thread maker;
  ~MC7b() {
    if (maker.joinable()) maker.detach();  // it only touches `made`
  }
};

}  // namespace

// MC7b: saved preflop solutions from disk. Two files made in-process with the real engines (a 6-max preflop
// solution, flops paid at equity, and an MC10 HU blueprint over synthetic buckets; one iteration each, the test
// equity tables) are opened through File ▸ Open's path: each opens as a preflop window at once, browses the
// preflop grid and Spots ▾ (6-max), and a postflop node of the blueprint.
void add_mc7b_steps(const GateHooks& hooks) {
  auto u = std::make_shared<MC7b>();
  u->m.h = hooks;
  const GateHooks& h = u->m.h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };
  add("mc7b-make", [u] {
    if (!u->maker.joinable()) {
      const std::filesystem::path src(GPUSOLVER_SOURCE_DIR);
      const std::string tables = (src / "tests" / "data" / "equity").string();
      u->six = u->m.h.docs / "mc7b_6max.isol";
      u->bp = u->m.h.docs / "mc7b_hu_blueprint.isol";
      u->maker = std::thread([made = u->made, six = u->six, bp = u->bp, src, tables] {
        std::string e = make_solution(src / "schemas/examples/v2/6max_100bb.ispot", {{"tables_dir", tables}}, six);
        if (e.empty())
          e = make_solution(src / "schemas/examples/v2/hu_100bb_blueprint.ispot",
                            {{"tables_dir", tables},
                             {"traversals_per_iteration", 4096},
                             {"abstraction", {{"fingerprint", "synthetic:mod:8,8,8"}}},
                             {"buckets", {{"flop", 8}, {"turn", 8}, {"river", 8}}}},
                            bp);
        made->error = e;
        made->done = true;
      });
    }
    if (!u->made->done) return false;
    u->maker.join();
    u->make_error = u->made->error;
    u->m.h.record("mc7b-make", u->make_error.empty(),
                  u->make_error.empty() ? "6-max preflop and HU blueprint solutions saved" : u->make_error);
    return true;
  }, 1200);
  // Each file opens as a preflop window at once: the kind is decided from the header before the window exists.
  auto open_step = [u, &add](const std::string& name, bool blueprint) {
    add(name, [u, name, blueprint] {
      MC7& m = u->m;
      if (!u->make_error.empty()) {
        m.h.record(name, false, "no file (see mc7b-make)");
        return true;
      }
      m.h.clear_events();
      m.P = m.h.app->open_path(blueprint ? u->bp : u->six);
      if (!m.P) {
        m.h.record(name, false, "File ▸ Open made no window");
        return true;
      }
      m.win().set_size(slint::LogicalSize({1280.0f, 840.0f}));
      m.start();
      const int seats = blueprint ? 2 : 6;
      m.need(m.P->preflop_tab() != nullptr, "the preflop setup tab");
      m.need(m.ws().browse_mode() && m.ws().preflop(), "a preflop browse window");
      m.need(m.ws().seat_count() == seats, std::to_string(seats) + " seats (" + std::to_string(m.ws().seat_count()) + ")");
      m.h.record(name, m.ok, m.verdict("opened " + (blueprint ? u->bp : u->six).filename().string()));
      return true;
    });
  };
  auto wait_open = [u](const std::string& name) {
    MC7& m = u->m;
    if (m.lost(name)) return true;
    const auto ph = m.ws().loader().phase();
    if (ph == gs::app::SolutionLoader::Phase::kFailed) {
      m.h.record(name, false, "the open failed: " + m.ws().loader().error().message);
      return true;
    }
    return ph == gs::app::SolutionLoader::Phase::kOpen && m.P->browser().snapshot() && !m.P->browser().loading() &&
           m.h.waited() >= 2;
  };
  auto close_step = [u, &add](const std::string& name) {
    add(name, [u, name] {
      MC7& m = u->m;
      if (!m.P) return true;
      if (m.alive() && m.h.waited() == 0) m.P->command("file.close");
      if (auto* c = m.h.app->confirm_dialog(); c && (*c)->window().is_visible()) {
        m.h.app->answer_confirm(DialogChoice::kDestructive);
        return false;
      }
      if (m.alive()) return false;
      m.P = nullptr;
      if (m.h.doc) m.h.doc->window()->show();
      return true;
    }, 120);
  };

  open_step("mc7b-open-6max", false);
  add("mc7b-6max-root", [u, wait_open] {
    MC7& m = u->m;
    if (!wait_open("mc7b-6max-root")) return false;
    if (m.gone() || !m.P->browser().snapshot()) return true;
    m.start();
    const auto* s = m.P->browser().snapshot();
    m.need(s->node().header.path == "-" || s->node().header.path.empty(), "at the root (" + s->node().header.path + ")");
    m.need(s->node().header.actor == 2, "UTG to act");
    m.need(s->node().seats.size() == 6, "six seats");
    const auto c = m.ps().get_chips();
    m.need(c && c->row_count() == 6, "six seat chips");
    m.need(!s->node().strategy.empty(), "a strategy grid");
    m.h.record("mc7b-6max-root", m.ok, m.verdict(m.chips()));
    m.h.shot(m.win(), "mc7b_6max_root.png");
    m.click_slot(pf_slot::kSpots);
    return true;
  }, 600);
  add("mc7b-6max-spots", [u] {
    MC7& m = u->m;
    if (m.lost("mc7b-6max-spots")) return true;
    if (!m.pf()->spots_ready() || m.h.waited() < 2) return false;
    m.start();
    const auto& sp = m.pf()->spots();
    m.need(m.ps().get_spots_open() && !sp.empty(), "Spots ▾ lists the saved solution's spots");
    m.h.record("mc7b-6max-spots", m.ok, m.verdict(std::to_string(sp.size()) + " spots"));
    m.h.shot(m.win(), "mc7b_6max_spots.png");
    m.P->browser().go_to("R250");
    return true;
  }, 300);
  add("mc7b-6max-node", [u] {
    MC7& m = u->m;
    if (m.lost("mc7b-6max-node")) return true;
    if (m.P->browser().loading() || !m.P->browser().snapshot() || m.h.waited() < 2) return false;
    m.start();
    const auto* s = m.P->browser().snapshot();
    m.need(s->node().header.path == "R250", "at R250 (" + s->node().header.path + ")");
    m.need(s->node().header.actor == 3, "HJ to act");
    m.h.record("mc7b-6max-node", m.ok, m.verdict(m.chips()));
    return true;
  }, 300);
  close_step("mc7b-6max-close");

  open_step("mc7b-open-blueprint", true);
  add("mc7b-blueprint-root", [u, wait_open] {
    MC7& m = u->m;
    if (!wait_open("mc7b-blueprint-root")) return false;
    if (m.gone() || !m.P->browser().snapshot()) return true;
    m.start();
    const auto* s = m.P->browser().snapshot();
    m.need(s->node().seats.size() == 2 && s->node().header.street == gs::api::Street::kPreflop, "a HU preflop root");
    m.need(!s->node().strategy.empty(), "a strategy grid");
    m.h.record("mc7b-blueprint-root", m.ok, m.verdict(m.chips()));
    m.P->browser().go_to("C/X/DQsJh2h");
    return true;
  }, 600);
  add("mc7b-blueprint-flop", [u] {
    MC7& m = u->m;
    if (m.lost("mc7b-blueprint-flop")) return true;
    if (m.P->browser().loading() || !m.P->browser().snapshot() || m.h.waited() < 2) return false;
    m.start();
    const auto* s = m.P->browser().snapshot();
    m.need(s->node().header.path == "C/X/DQsJh2h", "at C/X/DQsJh2h (" + s->node().header.path + ")");
    m.need(s->node().header.street == gs::api::Street::kFlop && s->node().header.board.size() == 3, "a flop node");
    m.need(!s->node().strategy.empty(), "the blueprint's postflop strategy");
    m.h.record("mc7b-blueprint-flop", m.ok,
               m.verdict("actor " + std::to_string(s->node().header.actor) + ", " +
                         std::to_string(s->node().header.actions.size()) + " actions"));
    m.h.shot(m.win(), "mc7b_blueprint_flop.png");
    return true;
  }, 300);
  close_step("mc7b-blueprint-close");
  add("mc7b-settle", [u] { return u->m.h.waited() >= 3; });
}

namespace {

// UA1: a copy of `in` whose card abstraction nobody has (the header's fingerprint and file hint rewritten, the
// sections copied byte for byte). Empty on success.
std::string rewrite_abstraction(const std::filesystem::path& in, const std::filesystem::path& out) {
  try {
    const gs::solfile::FileInfo fi = gs::solfile::read_container(in.string(), [](const std::string&) { return true; });
    nlohmann::json h = nlohmann::json::parse(fi.header_text);
    h.erase("sections");
    h["abstraction"]["fingerprint"] = "sha256:" + std::string(64, 'e');
    h["abstraction"]["file_hint"] = "ua1_nowhere.gsabs";
    std::vector<gs::solfile::ContainerSection> secs;
    for (const gs::solfile::SectionRef& s : fi.sections)
      secs.push_back({s.name, s.codec, s.street, gs::solfile::read_section(fi, s), s.required});
    std::ofstream o(out, std::ios::binary);
    o << gs::solfile::container_bytes(gs::solfile::json::parse(h.dump()), secs);
    return o ? std::string() : "write " + out.string();
  } catch (const std::exception& e) {
    return std::string("rewrite: ") + e.what();
  }
}

struct UA1 {
  MC7b b;  // the MC7 helper, the maker thread and its result
  std::filesystem::path six, hu, missing;
  int picked = 0;  // picker clicks so far
  std::string before;
};

// A card of the open card picker, clicked at its cell (the layout gate_nav.cpp's u4a-picker step uses).
void click_picker_card(Document& d, int card) {
  auto& w = *d.window();
  const float px = w.get_nav_picker_x(), py = w.get_nav_picker_y(), pw = w.get_nav_picker_width(),
              ph = w.get_nav_picker_height();
  const float cw = (pw - 12 - 18 - 36) / 13, rh = (ph - 22 - 16 - 22 - 9) / 4;
  const int col = 12 - gs::app::card_rank(card), row = 3 - gs::app::card_suit(card);
  click(w.window(), px + 6 + 18 + float(col) * (cw + 3) + cw / 2, py + 22 + 16 + float(row) * (rh + 3) + rh / 2);
}

int parse(const char* s) { return *gs::app::parse_card(s); }

}  // namespace

// UA1 (docs/design/ua1.md, Stage 2): the unified browser on blueprints. A 6-max blueprint (one size a street,
// synthetic buckets) opens preflop; at the BTN-vs-BB flop root the strip's Choose flop… opens the three-slot
// picker, three clicks deal Q♠J♥2♥; the flop node has the board and suit rows, two seat panels, the ≈ abstracted
// badge and runouts; Random Flop and Last Flop; the turn deal's street. Then a HU blueprint whose abstraction file
// is missing: the flop root says so, and Find abstraction file… reopens it with a chosen file.
void add_ua1_steps(const GateHooks& hooks) {
  auto u = std::make_shared<UA1>();
  u->b.m.h = hooks;
  const GateHooks& h = u->b.m.h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };
  add("ua1-make", [u] {
    MC7b& b = u->b;
    if (!b.maker.joinable()) {
      const std::filesystem::path src(GPUSOLVER_SOURCE_DIR);
      const std::string tables = (src / "tests" / "data" / "equity").string();
      u->six = b.m.h.docs / "ua1_6max_blueprint.isol";
      u->hu = b.m.h.docs / "ua1_hu_blueprint.isol";
      u->missing = b.m.h.docs / "ua1_hu_missing.isol";
      b.maker = std::thread([made = b.made, six = u->six, hu = u->hu, missing = u->missing, src, tables] {
        const nlohmann::json opts = {{"tables_dir", tables},
                                     {"traversals_per_iteration", 2048},
                                     {"abstraction", {{"fingerprint", "synthetic:mod:8,8,8"}}},
                                     {"buckets", {{"flop", 8}, {"turn", 8}, {"river", 8}}}};
        // 6-max: one size a street keeps the 49 heads-up flop trees small (as the engine's six-seat test).
        std::string e = make_solution(src / "schemas/examples/v2/6max_100bb_blueprint.ispot", opts, six,
                                      [](nlohmann::json& s) {
                                        nlohmann::json& t = s["tree"]["postflop"][0]["tree"];
                                        for (const char* st : {"flop", "turn", "river"})
                                          for (nlohmann::json& r : t["sizes"][st]) {
                                            r["bet"] = std::string(st) == "flop" ? "50" : "75";
                                            r["raise"] = "3x";
                                          }
                                        t["raise_cap"] = {1, 1, 1};
                                      });
        if (e.empty()) e = make_solution(src / "schemas/examples/v2/hu_100bb_blueprint.ispot", opts, hu);
        if (e.empty()) e = rewrite_abstraction(hu, missing);
        made->error = e;
        made->done = true;
      });
    }
    if (!b.made->done) return false;
    b.maker.join();
    b.make_error = b.made->error;
    b.m.h.record("ua1-make", b.make_error.empty(),
                 b.make_error.empty() ? "6-max blueprint, HU blueprint and its missing-abstraction copy saved"
                                      : b.make_error);
    return true;
  }, 3000);

  auto open_file = [u](const std::string& name, const std::filesystem::path& file) {
    MC7& m = u->b.m;
    if (!u->b.make_error.empty()) {
      m.h.record(name, false, "no file (see ua1-make)");
      return;
    }
    m.h.clear_events();
    m.P = m.h.app->open_path(file);
    if (!m.P) {
      m.h.record(name, false, "File ▸ Open made no window");
      return;
    }
    m.win().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    m.h.record(name, true, "opened " + file.filename().string());
  };
  // True once the window's solution is open and its first node shown (or the open failed: recorded).
  auto opened = [u](const std::string& name) {
    MC7& m = u->b.m;
    if (m.lost(name)) return true;
    const auto ph = m.ws().loader().phase();
    if (ph == gs::app::SolutionLoader::Phase::kFailed) {
      m.h.record(name, false, "the open failed: " + m.ws().loader().error().message);
      return true;
    }
    return ph == gs::app::SolutionLoader::Phase::kOpen && m.P->browser().snapshot() && !m.P->browser().loading() &&
           m.h.waited() >= 2;
  };
  auto at = [u](const std::string& path) {
    MC7& m = u->b.m;
    const auto* s = m.P->browser().snapshot();
    return !m.P->browser().loading() && s && s->node().header.path == path && m.h.waited() >= 2;
  };
  auto close_step = [u, &add](const std::string& name) {
    add(name, [u] {
      MC7& m = u->b.m;
      if (!m.P) return true;
      if (m.alive() && m.h.waited() == 0) m.P->command("file.close");
      if (auto* c = m.h.app->confirm_dialog(); c && (*c)->window().is_visible()) {
        m.h.app->answer_confirm(DialogChoice::kDestructive);
        return false;
      }
      if (m.alive()) return false;
      m.P = nullptr;
      if (m.h.doc) m.h.doc->window()->show();
      return true;
    }, 120);
  };
  // A step on an open window: skipped (recorded once by lost()) when the window is gone or never opened.
  auto skip = [u](const std::string& name) {
    MC7& m = u->b.m;
    if (!m.P) return true;
    return m.lost(name);
  };
  const std::string root6 = "F/F/F/R250/F/C";  // BTN opens, BB calls
  const std::string flop6 = root6 + "/DQsJh2h";

  add("ua1-open-6max", [u, open_file] {
    open_file("ua1-open-6max", u->six);
    return true;
  });
  add("ua1-6max-preflop", [u, opened, skip, root6] {
    MC7& m = u->b.m;
    if (skip("ua1-6max-preflop")) return true;
    if (!opened("ua1-6max-preflop")) return false;
    if (m.gone() || m.ws().loader().phase() != gs::app::SolutionLoader::Phase::kOpen) return true;
    m.start();
    const auto& vb = m.P->window()->global<ViewsBridge>();
    m.need(m.ws().preflop() && m.ws().seat_count() == 6, "a 6-seat preflop document");
    m.need(!vb.get_postflop_controls(), "no board or suit rows at a preflop node");
    m.need(!vb.get_runouts_shown(), "no runouts at a preflop node");
    m.need(std::string(m.ps().get_badge_text()).find("abstracted") == std::string::npos, "not ≈ abstracted preflop");
    m.h.record("ua1-6max-preflop", m.ok, m.verdict(m.chips()));
    m.P->browser().go_to(root6);
    return true;
  }, 600);
  // The flop root: the strip offers the flop; Choose flop… (a pointer click) opens the three-slot picker.
  add("ua1-flop-root", [u, at, skip, root6] {
    MC7& m = u->b.m;
    if (skip("ua1-flop-root")) return true;
    if (!at(root6)) return false;
    m.start();
    const auto* s = m.P->browser().snapshot();
    const std::string st(m.ps().get_state_text());
    m.need(m.P->browser().at_flop_root(), "a flop root");
    m.need(s->node().flags.postflop == gs::api::PostflopState::kAvailable, "postflop available");
    m.need(m.ps().get_flop_kind() == 1, "the strip's flop row offers the flop (" + std::to_string(m.ps().get_flop_kind()) + ")");
    m.need(st == "Flop: BB vs BTN", "\"Flop: BB vs BTN\" (" + st + ")");
    m.h.record("ua1-flop-root", m.ok, m.verdict(std::string(m.ps().get_flop_text())));
    m.h.shot(m.win(), "ua1_flop_root.png");
    m.h.clear_events();
    if (!m.click_slot(pf_slot::kChooseFlop)) {
      m.h.info("ua1-flop-root", "Choose flop… not on screen: ⌘K instead");
      m.P->command("nav.choose_card");
    }
    return true;
  }, 300);
  add("ua1-flop-picker", [u, skip] {
    MC7& m = u->b.m;
    if (skip("ua1-flop-picker")) return true;
    const auto* p = m.P->browser().chance_pick();
    const auto& g = m.P->window()->global<BrowserNav>();
    if (!p || p->loading || !g.get_pick_open() || m.h.waited() < 2) return false;
    m.start();
    m.need(m.h.saw("pf-flop:nav.choose_card") && m.h.saw("command:nav.choose_card"), "Choose flop… ran nav.choose_card");
    m.need(p->flop() && g.get_pick_flop(), "a flop picker");
    const auto cards = g.get_pick_cards();
    m.need(cards && cards->row_count() == 52, "52 cards");
    const std::string title(g.get_pick_title());
    m.need(title == "Flop: _ _ _", "title Flop: _ _ _ (" + title + ")");
    m.h.record("ua1-flop-picker", m.ok, m.verdict(title));
    m.h.shot(m.win(), "ua1_flop_picker.png");
    click_picker_card(*m.P, parse("Qs"));
    u->picked = 1;
    return true;
  }, 300);
  // Two more clicks, each after the last one filled its slot; the third deals the flop.
  for (const char* next : {"Jh", "2h"}) {
    add(std::string("ua1-flop-pick-") + next, [u, next] {
      MC7& m = u->b.m;
      if (!m.P || !m.alive()) return true;
      const auto* p = m.P->browser().chance_pick();
      if (!p) return true;  // closed (the flop-node step says what happened)
      if (int(p->slots.size()) < u->picked) return m.h.waited() > 100;
      if (m.h.waited() < 1) return false;
      click_picker_card(*m.P, parse(next));
      ++u->picked;
      return true;
    }, 120);
  }
  add("ua1-flop-node", [u, at, skip, flop6] {
    MC7& m = u->b.m;
    if (skip("ua1-flop-node")) return true;
    if (!at(flop6)) return false;
    m.start();
    const auto* s = m.P->browser().snapshot();
    const auto& vb = m.P->window()->global<ViewsBridge>();
    const auto& g = m.P->window()->global<BrowserNav>();
    m.need(m.h.saw("nav-pick:Qs") && m.h.saw("nav-pick:Jh") && m.h.saw("nav-pick:2h"), "three picker clicks");
    m.need(!g.get_pick_open(), "the picker closed with the deal");
    m.need(gs::app::postflop_node(s->node()) && s->node().header.street == gs::api::Street::kFlop, "a flop node");
    m.need(vb.get_postflop_controls(), "board and suit rows at the postflop node");
    m.need(vb.get_runouts_shown(), "runouts at the postflop node");
    const auto seats = vb.get_node_seats();
    const size_t n = seats ? seats->row_count() : 0;
    m.need(n == 2, "two seat panels (" + std::to_string(n) + ")");
    if (n == 2)
      m.need(std::string(seats->row_data(0)->name).find("BB") != std::string::npos &&
                 std::string(seats->row_data(1)->name).find("BTN") != std::string::npos,
             "BB and BTN");
    const auto data = vb.get_data_seats();
    m.need(data && data->row_count() == 2, "two data rows");
    const std::string badge(m.ps().get_badge_text()), st(m.ps().get_state_text());
    m.need(badge.find("≈ abstracted") != std::string::npos, "the ≈ abstracted badge (" + badge + ")");
    m.need(st == "Flop: BB to act", "\"Flop: BB to act\" (" + st + ")");
    int live = 0;
    const auto chips = m.ps().get_chips();
    for (size_t i = 0; chips && i < chips->row_count(); ++i) live += chips->row_data(i)->live;
    m.need(live == 2, "two live chips");
    m.need(m.ps().get_flop_kind() == 0, "no flop row past the flop root");
    m.h.record("ua1-flop-node", m.ok, m.verdict(m.P->browser().path() + ", " + badge + ", " + m.chips()));
    m.h.shot(m.win(), "ua1_6max_flop.png");
    u->before = m.P->browser().path();
    m.h.clear_events();
    m.P->command("nav.random_flop");
    return true;
  }, 600);
  add("ua1-random-flop", [u, skip, root6] {
    MC7& m = u->b.m;
    if (skip("ua1-random-flop")) return true;
    const auto* s = m.P->browser().snapshot();
    if (m.P->browser().loading() || !s || m.h.waited() < 2) return false;
    const std::string p = s->node().header.path;
    m.start();
    m.need(m.h.saw("command:nav.random_flop"), "Navigate ▸ Random Flop ran");
    m.need(p.starts_with(root6 + "/D") && p.size() == root6.size() + 8, "a flop under the root (" + p + ")");
    m.need(s->node().status.ok() && !s->node().strategy.empty(), "its strategy");
    m.need(m.ws().can("nav.last_flop"), "Last Flop offered");
    m.h.record("ua1-random-flop", m.ok, m.verdict(u->before + " -> " + p));
    u->before = p;
    m.h.clear_events();
    m.P->browser().go_to(root6);
    return true;
  }, 300);
  add("ua1-last-flop", [u, at, skip, root6] {
    MC7& m = u->b.m;
    if (skip("ua1-last-flop")) return true;
    if (!at(root6)) return false;
    if (m.h.waited() == 2) m.P->command("nav.last_flop");
    const auto* s = m.P->browser().snapshot();
    if (m.P->browser().loading() || !s || s->node().header.path == root6) return m.h.waited() > 200;
    m.h.record("ua1-last-flop", m.h.saw("command:nav.last_flop") && s->node().header.path == u->before,
               "from the flop root, Navigate ▸ Last Flop -> " + s->node().header.path + " (dealt last: " + u->before + ")");
    return true;
  }, 300);
  add("ua1-turn-go", [u, skip, flop6] {
    MC7& m = u->b.m;
    if (skip("ua1-turn-go")) return true;
    if (m.P->browser().loading()) return false;
    m.P->browser().go_to(flop6 + "/X/X");
    return true;
  }, 300);
  add("ua1-turn-deal", [u, at, skip, flop6] {
    MC7& m = u->b.m;
    if (skip("ua1-turn-deal")) return true;
    if (!at(flop6 + "/X/X")) return false;
    m.start();
    const std::string st(m.ps().get_state_text());
    m.need(st.starts_with("Turn: "), "the strip names the turn (" + st + ")");
    m.need(m.P->window()->global<ViewsBridge>().get_postflop_controls(), "postflop controls");
    m.h.record("ua1-turn-deal", m.ok, m.verdict(st));
    return true;
  }, 300);
  close_step("ua1-6max-close");

  // The missing abstraction: preflop browses; the flop root says why and offers Find abstraction file….
  add("ua1-open-missing", [u, open_file] {
    open_file("ua1-open-missing", u->missing);
    return true;
  });
  add("ua1-missing-preflop", [u, opened, skip] {
    MC7& m = u->b.m;
    if (skip("ua1-missing-preflop")) return true;
    if (!opened("ua1-missing-preflop")) return false;
    if (m.gone() || m.ws().loader().phase() != gs::app::SolutionLoader::Phase::kOpen) return true;
    m.start();
    const auto* s = m.P->browser().snapshot();
    m.need(!m.ws().loader().probe().abstraction_available, "the probe found no abstraction");
    m.need(s->node().status.ok() && !s->node().strategy.empty(), "preflop browses");
    m.need(m.ws().can("file.find_abstraction"), "Find Abstraction File… enabled");
    m.h.record("ua1-missing-preflop", m.ok, m.verdict(m.chips()));
    m.P->browser().go_to("C/X");
    return true;
  }, 600);
  add("ua1-missing-flop-root", [u, at, skip] {
    MC7& m = u->b.m;
    if (skip("ua1-missing-flop-root")) return true;
    if (!at("C/X")) return false;
    m.start();
    const auto* s = m.P->browser().snapshot();
    m.need(s->node().flags.postflop == gs::api::PostflopState::kAbstractionMissing, "postflop: abstraction missing");
    m.need(m.ps().get_flop_kind() == 3, "the strip's missing-abstraction row");
    m.need(std::string(m.ps().get_flop_text()).starts_with("Abstraction missing"), "its text");
    m.need(!m.ws().can("nav.random_flop"), "no Random Flop");
    m.h.record("ua1-missing-flop-root", m.ok, m.verdict(std::string(m.ps().get_flop_text())));
    m.h.shot(m.win(), "ua1_missing_abstraction.png");
    // Find abstraction file… (a pointer click), the scripted dialog answering a file that is not the abstraction.
    m.h.clear_events();
    m.h.answer_dialog(u->hu);
    if (!m.click_slot(pf_slot::kFindAbstraction)) {
      m.h.info("ua1-missing-flop-root", "Find abstraction file… not on screen: the menu item instead");
      m.P->command("file.find_abstraction");
    }
    return true;
  }, 300);
  add("ua1-find-abstraction", [u, skip] {
    MC7& m = u->b.m;
    if (skip("ua1-find-abstraction")) return true;
    if (!m.h.saw_prefix("find-abstraction:")) {
      if (m.h.waited() < 200) return false;
      m.h.record("ua1-find-abstraction", false, "Find abstraction file… did not reopen the solution");
      return true;
    }
    const auto* s = m.P->browser().snapshot();
    if (m.ws().loader().phase() != gs::app::SolutionLoader::Phase::kOpen || m.P->browser().loading() || !s ||
        s->node().header.path != "C/X" || m.h.waited() < 2)
      return false;
    m.start();
    m.need(m.ws().abstraction_file() == u->hu, "reopened with the chosen file");
    m.need(s->node().flags.postflop == gs::api::PostflopState::kAbstractionMissing, "still missing (not the abstraction)");
    m.need(m.ps().get_flop_kind() == 3, "the row stays");
    m.h.record("ua1-find-abstraction", m.ok,
               m.verdict("chose " + u->hu.filename().string() + ", reopened at " + s->node().header.path));
    return true;
  }, 600);
  close_step("ua1-missing-close");
  add("ua1-settle", [u] { return u->b.m.h.waited() >= 3; });
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps_mc7(1700, "mc7", add_mc7_steps);
const GateStepRegistration kGateSteps_mc7b(1710, "mc7b", add_mc7b_steps);
const GateStepRegistration kGateSteps_ua1(1720, "ua1", add_ua1_steps);

}  // namespace isolver
