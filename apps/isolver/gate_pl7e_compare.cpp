// PL7e-3 (docs/design/pl7e.md §4): GUI gate steps for Compare with Blueprint on PLO.
//
// Steps registered at key 2680 (PL7e-1 / PL7e-2 add theirs in gate_pl7e.cpp):
//   pl7e-compare-setup      two PLO4 documents on the stub engines (hu_postflop_omaha_stub as the exact solve,
//                           hu_postflop_omaha_stub_blueprint as the blueprint), solved, in the Browser; the exact
//                           window linked to the blueprint window (an exact link at flop decision DKh7d2c)
//   pl7e-compare-blueprint  Compare Nodes stays off with the node-lock reason; Compare with Blueprint… is on and
//                           opens the Compare window in its PLO form: the compare table of the hand view's groups
//                           (Hand, %Rng, per-action before → after with the change, EV), largest shift first, the
//                           blueprint caption, sortable; no per-combo grids
//   pl7e-compare-seat       the other seat: both sides query again; that seat does not act, so EV only; closing
//                           the window releases both solutions
//   pl7e-compare-close      both documents close cleanly
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

#include "app.hpp"
#include "app/plo_compare.hpp"
#include "compare_nodes_controller.hpp"
#include "document.hpp"
#include "gate_steps.hpp"
#include "gpusolver/api/engine.hpp"

namespace isolver {

namespace {

using nlohmann::json;

struct PL7eCompare {
  GateHooks h;
  Document* ex = nullptr;
  Document* bp = nullptr;
  bool ok = true;
  std::string why;
  bool linked = false;
  bool compared = false;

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
  void close(Document*& d) {
    if (alive(d)) d->close_now();
    d = nullptr;
  }
  // A PLO4 document of a small 3-bet-pot flop on `engine` (the doc's engine wins; the env is set for the gate's
  // --engine override too).
  Document* open(const char* engine) {
    gs::app::SpotDocument d;
    d.spot_json = R"({
      "schema": "gs.spot/2",
      "game": {"variant": "plo4", "limit": "pl", "chip_unit": 1, "bb": 2},
      "start": {"street": "flop", "board": "Kh7d2c", "pot": 40},
      "seats": [
        {"id": "BB", "stack": 60, "committed": 20, "range": "AAQJ,QJT9,AsAd8h8c"},
        {"id": "BTN", "stack": 60, "committed": 20, "range": "KKT9,T987,7766"}
      ],
      "tree": {"kind": "sizes", "sizes": {
        "flop": [{"seat": "BB", "bet": "50%", "raise": "pot"}, {"seat": "BTN", "bet": "50%", "raise": "pot"}],
        "turn": [{"seat": "BB", "bet": "pot"}, {"seat": "BTN", "bet": "pot"}],
        "river": [{"seat": "BB", "bet": "pot"}, {"seat": "BTN", "bet": "pot"}]
      }}
    })";
    d.engine = gs::app::SpotDocument::Engine{engine, 1, gs::api::Performance::kBalanced, "{}"};
    auto old = h.app->model().customize_env;
    const std::string id = engine;
    h.app->model().customize_env = [old, id](gs::app::WorkspaceEnv& e) {
      if (old) old(e);
      e.engine_id = id;
    };
    Document* doc = h.app->open_spot_document(std::move(d));
    h.app->model().customize_env = old;
    return doc;
  }
  // Build, solve and show the Browser; true when done (or failed: `ok` says which).
  bool ready(Document* d, const std::string& what) {
    if (!alive(d)) {
      need(false, what + " window");
      return true;
    }
    auto* w = d->workspace();
    const auto s = w->job().state();
    if (s == gs::api::JobState::kFailed) {
      need(false, what + " job failed");
      return true;
    }
    if (s == gs::api::JobState::kEmpty) {
      d->command("tree.build");
      return false;
    }
    if (s == gs::api::JobState::kReady) {
      d->command("solver.go");
      return false;
    }
    if (s != gs::api::JobState::kFinished) return false;
    if (w->tab() != gs::app::Tab::kBrowser) {
      d->command("view.tab.browser");
      return false;
    }
    return w->browser().snapshot() != nullptr && !w->browser().loading();
  }
};

std::string link_json() {
  return json{{"kind", "hu_flop_projection"},
              {"solution_id", ""},
              {"path", "DKh7d2c"},
              {"root", "-"},
              {"board", "Kh7d2c"},
              {"seat_ids", {"BB", "BTN"}},
              {"translation", {{"prefix", "DKh7d2c"}, {"suit_map", {0, 1, 2, 3}}}}}
      .dump();
}

void add_pl7e_compare_steps(const GateHooks& h) {
  auto st = std::make_shared<PL7eCompare>();
  st->h = h;

  h.add(
      "pl7e-compare-setup",
      [st] {
        if (st->h.waited() == 0) {
          st->start();
          st->ex = st->open("hu_postflop_omaha_stub");
          st->bp = st->open("hu_postflop_omaha_stub_blueprint");
          return false;
        }
        const bool a = st->ready(st->ex, "exact");
        const bool b = st->ready(st->bp, "blueprint");
        if ((!a || !b) && st->ok) return false;
        if (st->alive(st->ex) && st->alive(st->bp)) {
          auto* xw = st->ex->workspace();
          auto* bw = st->bp->workspace();
          st->need(xw->engine_id() == "hu_postflop_omaha_stub", "exact engine " + xw->engine_id());
          st->need(bw->engine_id() == "hu_postflop_omaha_stub_blueprint", "blueprint engine " + bw->engine_id());
          st->need(xw->omaha() && xw->browser().supports_hand_tables(), "exact: PLO with hand tables");
          // Before the link: Compare with Blueprint is off (no exact link), as in hold'em.
          st->need(!st->ex->menu_state("analysis.compare_blueprint").enabled, "off without an exact link");
          gs::app::ExactLink link;
          link.derived_from_json = link_json();
          link.link_json = link.derived_from_json;
          link.blueprint = bw;
          link.blueprint_title = "PLO4 blueprint (stub)";
          xw->set_exact_link(link);
          st->linked = true;
        }
        st->h.record("pl7e-compare-setup", st->ok, st->verdict("exact + blueprint PLO4 windows, linked"));
        return true;
      },
      400);

  h.add(
      "pl7e-compare-blueprint",
      [st] {
        if (!st->linked || !st->alive(st->ex) || !st->alive(st->bp)) {
          st->h.record("pl7e-compare-blueprint", false, "no linked PLO windows");
          return true;
        }
        Document* d = st->ex;
        CompareNodesController* c = d->compare_nodes();
        if (st->h.waited() == 0) {
          st->start();
          d->refresh_menus();
          // Compare Nodes: off, with the node-lock reason in the status bar.
          st->need(!d->menu_state("analysis.compare_nodes").enabled, "Compare Nodes off for PLO");
          st->h.clear_events();
          d->command("analysis.compare_nodes");
          st->need(st->h.saw(std::string("status:") + gs::app::kPloCompareNodesReason), "Compare Nodes reason");
          // Compare with Blueprint: on, and it opens the PLO compare table.
          st->need(d->menu_state("analysis.compare_blueprint").enabled, "Compare with Blueprint on for PLO");
          st->h.clear_events();
          d->command("analysis.compare_blueprint");
          return false;
        }
        if ((!c || !c->is_open() || !st->h.saw_prefix("compare-plo:")) && st->h.waited() < 200) return false;
        st->need(st->h.saw("compare-blueprint:-|-"), "the two root nodes compared");
        st->need(c && c->is_open() && c->plo_mode(), "Compare window in its PLO form");
        if (c && c->window()) {
          auto& w = *c->window();
          const auto& m = c->plo_model();
          st->need(w.get_plo(), "CompareNodesWindow.plo");
          st->need(w.get_plo_rows()->row_count() > 0 && w.get_plo_rows()->row_count() == m.rows().size(),
                   "compare rows (" + std::to_string(w.get_plo_rows()->row_count()) + ")");
          st->need(w.get_plo_columns()->row_count() == m.columns().size() && !m.columns().empty(),
                   "action columns");
          st->need(std::string(w.get_plo_caption()) == gs::app::PloCompareModel::kBlueprintCaption,
                   "blueprint caption");
          st->need(std::string(w.get_plo_sort_key()) == "shift" && w.get_plo_sort_descending(),
                   "largest shift first");
          st->need(w.get_seat_deltas()->row_count() == 2, "seat deltas");
          st->need(w.get_action_deltas()->row_count() == m.columns().size(), "action deltas");
          st->need(std::string(w.get_before_label()) == "Blueprint" && std::string(w.get_after_label()) == "Exact",
                   "labels");
          for (size_t i = 1; i < m.rows().size(); ++i)
            st->need(m.rows()[i - 1].shift >= m.rows()[i].shift, "sorted by shift");
          if (auto r = w.get_plo_rows()->row_data(0)) {
            st->need(std::string(r->a0).find("→") != std::string::npos, "before → after cell");
            st->need(r->ev_has && std::string(r->ev_delta) != "–", "EV change");
            st->need(std::string(r->shift).ends_with("%"), "shift column");
          }
          st->h.shot(w.window(), "pl7e_compare_blueprint.png");
          // Sort by hand name.
          w.invoke_plo_sort("label");
          st->need(std::string(w.get_plo_sort_key()) == "label" && !w.get_plo_sort_descending(), "sort by Hand");
          st->need(st->h.saw("compare-plo-sort:label"), "sort event");
          st->h.record("pl7e-compare-blueprint", st->ok,
                       st->verdict(std::to_string(m.rows().size()) + " groups, " +
                                   std::to_string(m.columns().size()) + " actions"));
          st->compared = st->ok;
        } else {
          st->h.record("pl7e-compare-blueprint", false, st->verdict("no Compare window"));
        }
        return true;
      },
      260);

  h.add(
      "pl7e-compare-seat",
      [st] {
        Document* d = st->ex;
        CompareNodesController* c = st->alive(d) ? d->compare_nodes() : nullptr;
        if (!st->compared || !c || !c->window()) {
          st->h.record("pl7e-compare-seat", false, "no PLO Compare window");
          return true;
        }
        auto& w = *c->window();
        if (st->h.waited() == 0) {
          st->start();
          st->h.clear_events();
          w.invoke_seat_changed(1);  // the other seat: both sides query again off the UI thread
          return false;
        }
        if (!st->h.saw_prefix("compare-plo:") && st->h.waited() < 200) return false;
        const auto& m = c->plo_model();
        st->need(st->h.saw("compare-seat:1"), "seat event");
        st->need(st->h.saw_prefix("compare-plo:"), "the table queried again");
        st->need(w.get_selected_seat() == 1 && !w.get_plo_busy(), "seat 1 selected, not busy");
        // The non-acting seat has no actions: EV only.
        st->need(m.valid() && m.columns().empty() && !m.rows().empty(), "EV-only rows for the other seat");
        st->need(w.get_plo_rows()->row_count() == m.rows().size() && w.get_plo_columns()->row_count() == 0,
                 "table pushed");
        const size_t groups = m.rows().size();
        st->need(c->plo_holds_sources(), "holds both solutions while open");
        c->close();
        // Closed: the blueprint's solution is no longer held by the hidden window.
        st->need(!c->plo_holds_sources() && !c->is_open(), "solutions released on close");
        st->h.record("pl7e-compare-seat", st->ok, st->verdict(std::to_string(groups) + " groups, EV only"));
        return true;
      },
      220);

  h.add(
      "pl7e-compare-close",
      [st] {
        st->start();
        st->close(st->ex);
        st->close(st->bp);
        st->need(!st->alive(st->ex) && !st->alive(st->bp), "both windows closed");
        st->h.record("pl7e-compare-close", st->ok, st->verdict("closed"));
        return true;
      },
      40);
}

const GateStepRegistration kGateSteps(2680, "pl7e-compare", add_pl7e_compare_steps);

}  // namespace

}  // namespace isolver
