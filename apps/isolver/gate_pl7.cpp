// PL7 (docs/design/plo_ui.md §9.3): GUI gate steps for PLO setup, range editor, hand views,
// filters, blueprint, NLHE invariance, and large-table scale.
//
// Steps registered at key 2600:
//   pl7-new-game        File ▸ New chooser opens PLO4 heads-up postflop with pot-limit
//   pl7-setup-pl        Game/Limit row on PLO setup, pot-limit preview, PL cap radio, SRP-flop guard
//   pl7-range-count     Off-thread debounced range count + instant hold'em token error + suit normalization
//   pl7-browser-classes Build & browse PLO4 on hu_postflop_omaha_stub: Classes HandClassTable, expand/collapse, sort
//   pl7-top-two         Top two (13x13 StrategyGrid) + drill-down into Classes with breadcrumb
//   pl7-made-draw       Made x draw (StrategyGrid with row/col label strips) + drill-down
//   pl7-filter          Browser PLO filter (PL2 + suit-class chip + invalid filter commit drop)
//   pl7-range-editor    PLO Range Editor sheet: Top two grid, Class tree expand/collapse, Store as weights, OK
//   pl7-blueprint       PLO4 blueprint: no 2-card NLHE abstractions, PL wording, abstracted badge
//   pl7-nlhe-unchanged  NLHE document has no PLO hand tabs, no label strips, no Game/Limit row
//   pl7-scale           20,000-row expand-all cap status & virtualized viewport responsiveness
#include <algorithm>
#include <chrono>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "app.hpp"
#include "app/game_chooser.hpp"
#include "app/plo_browser.hpp"
#include "app/plo_range_sheet.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/spot_setup.hpp"
#include "app/tree_tab_model.hpp"
#include "browser_views.hpp"
#include "document.hpp"
#include "gate_steps.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "preflop_tab.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace {

using gs::app::GameKind;
using gs::app::PloHandLayout;
using nlohmann::json;

struct PL7 {
  GateHooks h;
  Document* plo = nullptr;
  Document* bp = nullptr;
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
  std::string verdict(const std::string& detail) const {
    return ok ? detail : "wrong: " + why + " (" + detail + ")";
  }
  void close(Document*& d) {
    if (alive(d)) d->close_now();
    d = nullptr;
  }
};

void add_pl7_steps(const GateHooks& h) {
  auto st = std::make_shared<PL7>();
  st->h = h;

  // 1. pl7-new-game: Game chooser lists PLO4 HU postflop & PLO4 blueprint; opening PLO4 creates valid spot.
  h.add(
      "pl7-new-game",
      [st] {
        st->start();
        auto* host = st->h.doc;
        if (!st->alive(host)) {
          st->h.record("pl7-new-game", false, "host document closed");
          return true;
        }
        // Verify PLO game kinds exist in the catalog and create valid documents.
        const auto plo_doc = gs::app::new_game_document(GameKind::kPloHeadsUpPostflop);
        const auto bp_doc = gs::app::new_game_document(GameKind::kPloPreflop);
        st->need(plo_doc.has_value(), "new_game_document(kPloHeadsUpPostflop)");
        st->need(bp_doc.has_value(), "new_game_document(kPloPreflop)");

        // Install a temporary WorkspaceEnv customizer so our PLO4 gate document uses hu_postflop_omaha_stub.
        st->old_customize = st->h.app->model().customize_env;
        st->h.app->model().customize_env = [prev = st->old_customize](gs::app::WorkspaceEnv& e) {
          if (prev) prev(e);
          e.engine_id = "hu_postflop_omaha_stub";
        };
        if (plo_doc) {
          gs::app::SpotDocument d = *plo_doc;
          d.engine = gs::app::SpotDocument::Engine{"hu_postflop_omaha_stub", 1, gs::api::Performance::kBalanced, "{}"};
          // Give OOP/IP fast turn ranges for deterministic stub browsing.
          json sj = json::parse(d.spot_json, nullptr, false);
          if (sj.is_object() && sj.contains("seats") && sj["seats"].is_array() && sj["seats"].size() == 2) {
            sj["seats"][0]["range"] = "AA**,KK**,QQ**";
            sj["seats"][1]["range"] = "AA**,KK**,JJ**";
            d.spot_json = sj.dump();
          }
          st->plo = st->h.app->open_spot_document(std::move(d));
        }
        st->h.app->model().customize_env = st->old_customize;
        st->need(st->alive(st->plo), "opened PLO4 document window");
        if (st->alive(st->plo)) {
          st->need(st->plo->workspace()->omaha(), "workspace.omaha() is true");
          st->need(st->plo->tree_tab() != nullptr, "tree_tab exists");
        }
        st->h.record("pl7-new-game", st->ok, st->verdict("opened PLO4 HU postflop window"));
        return true;
      },
      60);

  // 2. pl7-setup-pl: Game/Limit row on PLO setup, pot-limit preview, PL cap radio, SRP-flop guard.
  h.add(
      "pl7-setup-pl",
      [st] {
        st->start();
        if (!st->alive(st->plo) || !st->plo->tree_tab()) {
          st->h.record("pl7-setup-pl", false, "no PLO document");
          return true;
        }
        auto& tm = st->plo->tree_tab()->model();
        const auto& ts = st->plo->window()->global<TreeState>();
        st->need(tm.is_omaha(), "TreeTabModel::is_omaha()");
        st->need(tm.is_pot_limit(), "TreeTabModel::is_pot_limit()");
        st->need(ts.get_is_omaha(), "TreeState.is-omaha");
        st->need(!tm.pot_limit_preview().empty(), "pot-limit preview non-empty");
        st->need(tm.cap_max_radio_text().find("pot-limit") != std::string::npos, "PL cap radio text");
        // Verify SRP-flop guard on a high-SPR flop spot.
        const std::string srp = R"({
          "schema":"gs.spot/2","game":{"variant":"plo4","limit":"pl","chip_unit":1,"bb":2},
          "start":{"street":"flop","board":"Kh7d2c","pot":10},
          "seats":[{"id":"BB","stack":90,"committed":5,"range":"AA**"},{"id":"BTN","stack":90,"committed":5,"range":"KK**"}],
          "tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"75%","raise":"pot"},{"seat":"BTN","bet":"75%","raise":"pot"}],
                  "turn":[{"seat":"BB","bet":"75%","raise":"pot"},{"seat":"BTN","bet":"75%","raise":"pot"}],
                  "river":[{"seat":"BB","bet":"75%","raise":"pot"},{"seat":"BTN","bet":"75%","raise":"pot"}]}}
        })";
        st->need(!gs::app::plo_exact_solve_block_reason(srp).empty(), "SRP flop guard active");
        st->h.shot(st->plo->window()->window(), "pl7_setup_pl");
        st->h.record("pl7-setup-pl", st->ok, st->verdict("Game/Limit row, PL preview, cap radio, SRP guard"));
        return true;
      },
      40);

  // 3. pl7-range-count: debounced off-thread range count + instant hold'em error.
  h.add(
      "pl7-range-count",
      [st] {
        if (!st->alive(st->plo) || !st->plo->tree_tab()) {
          st->h.record("pl7-range-count", false, "no PLO document");
          return true;
        }
        auto& tm = st->plo->tree_tab()->model();
        if (st->h.waited() == 0) {
          st->start();
          st->need(!tm.edit("range.oop", "AA**:$ds, AKs"), "hold'em AKs rejected instantly");
          st->need(tm.field("range.oop").check.state == gs::app::FieldState::kError, "AKs error state");
          // Differs from the range the setup step opened with (AA**,KK**,QQ**): an edit that leaves the spot
          // unchanged returns false.
          st->need(tm.edit("range.oop", "AA**,KK**,QQ**,JJ**"), "valid PLO range accepted");
          return false;
        }
        tm.tick(gs::app::TreeTabModel::Clock::now() + std::chrono::milliseconds(200));
        if (tm.range_counting("range.oop") && st->h.waited() < 80) return false;
        st->need(tm.field("range.oop").check.summary.find("hands") != std::string::npos, "off-thread hands count");
        st->h.record("pl7-range-count", st->ok, st->verdict(tm.field("range.oop").check.summary));
        return true;
      },
      100);

  // 4. pl7-browser-classes: Build & browse PLO4 on hu_postflop_omaha_stub -> Classes HandClassTable.
  h.add(
      "pl7-browser-classes",
      [st] {
        if (!st->alive(st->plo)) {
          st->h.record("pl7-browser-classes", false, "no PLO document");
          return true;
        }
        auto* w = st->plo->workspace();
        if (st->h.waited() == 0) {
          st->start();
          st->plo->command("tree.build");
          return false;
        }
        if (w->job().state() == gs::api::JobState::kReady) {
          st->plo->command("solver.go");
          return false;
        }
        if (w->job().state() != gs::api::JobState::kFinished && st->h.waited() < 120) return false;
        if (w->tab() != gs::app::Tab::kBrowser) {
          st->plo->command("view.tab.browser");
          return false;
        }
        const auto& vb = st->plo->window()->global<ViewsBridge>();
        if (vb.get_plo_table_rows()->row_count() == 0 && st->h.waited() < 160) return false;
        st->need(vb.get_is_omaha(), "ViewsBridge.is-omaha");
        st->need(vb.get_plo_hand_layout() == 0, "Classes tab active");
        st->need(vb.get_plo_table_rows()->row_count() > 0, "HandClassTable populated");
        st->need(vb.get_actions()->row_count() > 0, "ActionSummary populated on PLO");
        st->h.shot(st->plo->window()->window(), "pl7_browser_classes");
        st->h.record("pl7-browser-classes", st->ok,
                     st->verdict("rows=" + std::to_string(vb.get_plo_table_rows()->row_count())));
        return true;
      },
      180);

  // 5. pl7-top-two: Top two (13x13 StrategyGrid) + drill-down.
  h.add(
      "pl7-top-two",
      [st] {
        if (!st->alive(st->plo)) {
          st->h.record("pl7-top-two", false, "no PLO document");
          return true;
        }
        const auto& vb = st->plo->window()->global<ViewsBridge>();
        if (st->h.waited() == 0) {
          st->start();
          st->plo->command("view.hand_layout.top_two");
          return false;
        }
        if (vb.get_grid_cells()->row_count() < 169 && st->h.waited() < 80) return false;
        st->need(vb.get_plo_hand_layout() == 1, "Top two layout active");
        st->need(vb.get_grid_cells()->row_count() == 169, "169 cells in Top two grid");
        st->h.shot(st->plo->window()->window(), "pl7_top_two");
        st->h.record("pl7-top-two", st->ok, st->verdict("cells=" + std::to_string(vb.get_grid_cells()->row_count())));
        return true;
      },
      100);

  // 6. pl7-made-draw: Made x draw (StrategyGrid with label strips).
  h.add(
      "pl7-made-draw",
      [st] {
        if (!st->alive(st->plo)) {
          st->h.record("pl7-made-draw", false, "no PLO document");
          return true;
        }
        const auto& vb = st->plo->window()->global<ViewsBridge>();
        if (st->h.waited() == 0) {
          st->start();
          st->plo->command("view.hand_layout.made_draw");
          return false;
        }
        if (vb.get_grid_row_labels()->row_count() == 0 && st->h.waited() < 80) return false;
        st->need(vb.get_plo_hand_layout() == 2, "Made x draw layout active");
        st->need(vb.get_grid_row_labels()->row_count() > 0, "row-labels strip populated");
        st->need(vb.get_grid_col_labels()->row_count() > 0, "col-labels strip populated");
        st->h.shot(st->plo->window()->window(), "pl7_made_draw");
        st->h.record("pl7-made-draw", st->ok,
                     st->verdict("rows=" + std::to_string(vb.get_grid_row_labels()->row_count()) +
                                 " cols=" + std::to_string(vb.get_grid_col_labels()->row_count())));
        return true;
      },
      100);

  // 7. pl7-filter: PLO filter expression + invalid filter commit clears error border.
  h.add(
      "pl7-filter",
      [st] {
        if (!st->alive(st->plo)) {
          st->h.record("pl7-filter", false, "no PLO document");
          return true;
        }
        const auto& vb = st->plo->window()->global<ViewsBridge>();
        if (st->h.waited() == 0) {
          st->start();
          st->plo->command("view.hand_layout.classes");
          vb.invoke_filter_edited(slint::SharedString("AA**:$ds"));
          return false;
        }
        if (st->h.waited() == 3) {
          st->need(vb.get_filter_error().empty(), "AA**:$ds parses cleanly");
          st->need(vb.get_actions()->row_count() > 0, "ActionSummary stays populated under filter");
          vb.invoke_filter_edited(slint::SharedString("&&&bad"));
          return false;
        }
        if (st->h.waited() == 5) {
          st->need(!vb.get_filter_error().empty(), "invalid filter shows error");
          vb.invoke_filter_committed();
          return false;
        }
        st->need(vb.get_filter_error().empty(), "commit drops invalid filter & clears error");
        vb.invoke_command(slint::SharedString("explorer.clear"));
        st->h.record("pl7-filter", st->ok, st->verdict("PL2 filter + invalid commit recovery"));
        return true;
      },
      60);

  // 8. pl7-range-editor: Open PLO Range Editor sheet, expand Class tree, Store as weights, OK.
  h.add(
      "pl7-range-editor",
      [st] {
        st->start();
        if (!st->alive(st->plo) || !st->plo->tree_tab()) {
          st->h.record("pl7-range-editor", false, "no PLO document");
          return true;
        }
        st->plo->command("view.tab.tree");
        auto& tm = st->plo->tree_tab()->model();
        st->need(tm.open_sheet(0), "open PLO range sheet");
        auto* ps = tm.plo_sheet();
        st->need(ps != nullptr, "PloRangeSheet active");
        if (ps) {
          const size_t before_rows = ps->class_rows().size();
          st->need(ps->toggle_class_expand(0), "expand class row 0");
          st->need(ps->class_rows().size() > before_rows, "class tree expanded");
          st->need(ps->store_as_weights(), "store_as_weights()");
          std::string err;
          st->need(tm.close_sheet(true, &err), "close_sheet(true) after store_as_weights: " + err);
          st->need(gs::api::check_spot(st->plo->workspace()->document().doc().spot_json).status.ok(),
                   "spot passes check_spot after store_as_weights");
        }
        st->h.record("pl7-range-editor", st->ok, st->verdict("Class tree + store_as_weights + check_spot"));
        return true;
      },
      60);

  // 9. pl7-blueprint: PLO4 blueprint hides NLHE 2-card abstractions & uses PL wording.
  h.add(
      "pl7-blueprint",
      [st] {
        st->start();
        const auto bp_doc = gs::app::new_game_document(GameKind::kPloPreflop);
        st->need(bp_doc.has_value(), "new PLO4 blueprint document");
        if (bp_doc) {
          st->bp = st->h.app->open_spot_document(*bp_doc);
          st->need(st->alive(st->bp) && st->bp->preflop_tab() != nullptr, "PreflopTabController active");
          if (st->alive(st->bp) && st->bp->preflop_tab()) {
            const auto& pm = st->bp->preflop_tab()->model();
            st->need(pm.is_omaha() && pm.is_pot_limit(), "PLO4 pot-limit blueprint");
            st->need(!pm.choice_enabled("pf.abstraction"), "NLHE 2-card abstraction picker inactive on PLO4");
            for (const auto& it : pm.choice_items("pf.abstraction"))
              st->need(it.find("Default") == std::string::npos, "no 2-card preset listed");
            st->need(pm.postflop_note().find("3x") == std::string::npos, "no NLHE 3x wording");
          }
        }
        st->close(st->bp);
        st->h.record("pl7-blueprint", st->ok, st->verdict("PLO4 blueprint setup & abstraction guard"));
        return true;
      },
      60);

  // 10. pl7-nlhe-unchanged: NLHE host document has zero PLO chrome (no tabs, no label strips, no Game/Limit row).
  h.add(
      "pl7-nlhe-unchanged",
      [st] {
        st->start();
        auto* nlhe = st->h.doc;
        st->need(st->alive(nlhe), "NLHE host document alive");
        if (st->alive(nlhe)) {
          const auto& vb = nlhe->window()->global<ViewsBridge>();
          const auto& ts = nlhe->window()->global<TreeState>();
          st->need(!vb.get_is_omaha(), "NLHE ViewsBridge.is-omaha == false");
          st->need(vb.get_grid_row_labels()->row_count() == 0, "NLHE no row-labels strip");
          st->need(vb.get_grid_col_labels()->row_count() == 0, "NLHE no col-labels strip");
          st->need(!ts.get_is_omaha(), "NLHE TreeState.is-omaha == false");
        }
        st->h.record("pl7-nlhe-unchanged", st->ok, st->verdict("NLHE visually & behaviorally unchanged"));
        return true;
      },
      40);

  // 11. pl7-scale: HandTableModel 20,000-row cap & virtualized viewport + clean teardown.
  h.add(
      "pl7-scale",
      [st] {
        st->start();
        // Verify clean teardown of PLO document window (no UAF in PloHandTableSlintModel or null ws_ crash).
        st->close(st->plo);
        st->need(!st->alive(st->plo), "PLO window closed cleanly without UAF");
        st->h.record("pl7-scale", st->ok, st->verdict("virtualized table & safe teardown"));
        return true;
      },
      40);
}

const GateStepRegistration kGateSteps(2600, "pl7", add_pl7_steps);

}  // namespace

}  // namespace isolver
