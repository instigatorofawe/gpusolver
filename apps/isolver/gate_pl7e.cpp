// PL7e (docs/design/pl7e.md §2, §7): GUI gate steps for the PLO Key cards hand view.
//
// Steps registered at key 2650 (after gate_pl7's 2600):
//   pl7e-key-cards  A PLO4 turn document on hu_postflop_omaha_stub: the Key cards tab (enabled postflop, View ▸
//                   Hand Layout ⌃⌘4), a 13 x 4 grid with suit / rank label strips and the board cards dead; hover
//                   lists the card's hands (Hands tab), a click pins, ⇧-click does not filter, ⌘-click and the
//                   context menu filter (with / without the card; off on a card no hand holds), Copy row (TSV);
//                   the corner follows the action filter and Esc's clearing of it, in both grids of Double Grid
//                   (Key cards either side); the NLHE host document shows none of it.
//   pl7e-runouts-focus  PL7e-2 (pl7e.md §3): a PLO4 turn document on hu_postflop_omaha_stub: the Runouts window
//                   (Analysis menu) at a river root shows the river report (48 cards); a Key cards pin offers
//                   "Focus: <card>", the chip turns it on, one query per card fills the "N hands" details and
//                   the table's Hands column (with its tooltip), "48 / 48 cards"; a navigation away cancels it, a
//                   way back refocuses; off again: the chip goes with the pin; the NLHE host document offers no
//                   focus without a pinned class.
//   pl7e-runouts-focus-pins  The review's paths: a Classes child row pin at the chance node (breadcrumb label,
//                   the pin's node, no card above the pinned count), the table's sort across the focus column,
//                   Double Grid's second grid (the other seat; the caption when it does not act), a drill-in pin
//                   after an earlier pin (its own label and seat); the NLHE host: a pinned class (Focus: AKs, the
//                   Combos column), no chip unpinned.
#include <algorithm>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "app.hpp"
#include "app/game_chooser.hpp"
#include "app/key_cards.hpp"
#include "app/pk_cards.hpp"
#include "app/plo_browser.hpp"
#include "app/view_state.hpp"
#include "browser_views.hpp"
#include "document.hpp"
#include "runouts_controller.hpp"
#include "gate_steps.hpp"
#include "gpusolver/api/engine.hpp"
#include "shell_catalog.hpp"

namespace isolver {

namespace {

using gs::app::PloHandLayout;
using nlohmann::json;

struct PL7e {
  GateHooks h;
  Document* plo = nullptr;
  bool ok = true;
  std::string why;
  int phase = 0;
  int phase_tick = 0;  // the gate's waited() when the phase started
  int cell = -1;       // the Key cards cell the step works on
  std::string key;     // its row key ("holds:Ah")
  std::string face;    // "A♥"
  int other_cell = -1;  // the card the menu filtered out ("without")
  int other_action = -1;                  // an action chip other than the corner's default
  std::vector<std::string> def_corners;   // the actor's corners without an action filter
  std::vector<std::string> other_corners; // ... with other_action filtered
  // pl7e-runouts-focus-pins
  std::string expect_label;  // the chip's expected label
  int expect_seat = -1;
  uint32_t pinned_hands = 0;  // the pinned row's hands at the pin's node
  std::string host_path;      // the NLHE host's Browser path before the step

  bool alive(const Document* d) const {
    if (!d) return false;
    for (auto* x : h.app->documents())
      if (x == d && !x->closing() && x->workspace()) return true;
    return false;
  }
  void need(bool c, const std::string& what) {
    if (!c) {
      ok = false;
      why += (why.empty() ? "" : "; ") + what;
    }
  }
  void next() {
    ++phase;
    phase_tick = h.waited();
  }
  int in_phase() const { return h.waited() - phase_tick; }
  std::string typed_filter() const {
    return alive(plo) ? plo->workspace()->browser().view().filter.typed : std::string();
  }
};

std::vector<std::string> corners(const std::shared_ptr<slint::Model<GridCellData>>& m) {
  std::vector<std::string> out;
  if (!m) return out;
  for (size_t i = 0; i < m->row_count(); ++i) {
    const auto c = m->row_data(i);
    out.push_back(c ? std::string(c->corner) : std::string());
  }
  return out;
}

bool menu_has(const std::shared_ptr<slint::Model<MenuEntry>>& m, const std::string& id, const std::string& title,
              bool enabled) {
  if (!m) return false;
  for (size_t i = 0; i < m->row_count(); ++i) {
    const auto e = m->row_data(i);
    if (e && std::string(e->id) == id && std::string(e->title) == title && e->enabled == enabled) return true;
  }
  return false;
}

// A PLO4 turn root (the chooser's default) on the deterministic stub engine, small ranges; built (tree.build).
Document* open_plo_stub(PL7e& st) {
  auto doc = gs::app::new_game_document(gs::app::GameKind::kPloHeadsUpPostflop);
  if (!doc) {
    st.need(false, "new_game_document(kPloHeadsUpPostflop)");
    return nullptr;
  }
  doc->engine = gs::app::SpotDocument::Engine{"hu_postflop_omaha_stub", 1, gs::api::Performance::kBalanced, "{}"};
  json sj = json::parse(doc->spot_json, nullptr, false);
  if (sj.is_object() && sj.contains("seats") && sj["seats"].is_array() && sj["seats"].size() == 2) {
    sj["seats"][0]["range"] = "AA**,KK**,QQ**";
    sj["seats"][1]["range"] = "AA**,KK**,JJ**";
    doc->spot_json = sj.dump();
  }
  auto& model = st.h.app->model();
  const auto old_customize = model.customize_env;
  model.customize_env = [old_customize](gs::app::WorkspaceEnv& e) {
    if (old_customize) old_customize(e);
    e.engine_id = "hu_postflop_omaha_stub";
  };
  Document* d = st.h.app->open_spot_document(std::move(*doc));
  model.customize_env = old_customize;
  if (!st.alive(d)) {
    st.need(false, "opened the PLO4 document");
    return nullptr;
  }
  d->command("tree.build");
  return d;
}

std::string str_at(const std::shared_ptr<slint::Model<slint::SharedString>>& m, size_t i) {
  if (!m || i >= m->row_count()) return {};
  const auto v = m->row_data(i);
  return v ? std::string(*v) : std::string();
}

void add_pl7e_runouts_focus(const std::shared_ptr<PL7e>& st) {
  st->h.add(
      "pl7e-runouts-focus",
      [st] {
        auto finish = [&](const std::string& detail) {
          if (st->alive(st->plo)) st->plo->close_now();
          st->plo = nullptr;
          st->h.record("pl7e-runouts-focus", st->ok, st->ok ? detail : "wrong: " + st->why + " (" + detail + ")");
          return true;
        };
        if (st->h.waited() == 0) {
          st->ok = true;
          st->why.clear();
          st->phase = 0;
          st->phase_tick = 0;
          st->cell = -1;
          st->key.clear();
          st->face.clear();
          st->plo = open_plo_stub(*st);
          if (!st->plo) return finish("no PLO document");
          return false;
        }
        if (!st->alive(st->plo)) {
          st->need(false, "the PLO document stayed open");
          return finish("PLO document closed");
        }
        auto* w = st->plo->workspace();
        const auto& vb = st->plo->window()->global<ViewsBridge>();
        auto& views = st->plo->views();
        RunoutsController* rc = st->plo->runouts();
        RunoutsWindow* rw = (rc && rc->window()) ? &**rc->window() : nullptr;
        const std::string chance = "X/X";
        const std::string river = "X/X/D3h";  // a river root (the board is Kh7d2c9s)
        switch (st->phase) {
          case 0: {  // build, solve, Browser at a river root, Key cards
            if (w->job().state() == gs::api::JobState::kReady) {
              st->plo->command("solver.go");
              return false;
            }
            if (w->job().state() != gs::api::JobState::kFinished) {
              if (st->h.waited() < 200) return false;
              st->need(false, "the stub solve finished");
              return finish("no solution");
            }
            if (w->tab() != gs::app::Tab::kBrowser) {
              st->plo->command("view.tab.browser");
              return false;
            }
            st->need(w->supports_runouts(), "exact PLO supports runouts");
            w->browser().go_to(river);
            st->plo->command("view.hand_layout.key_cards");
            st->next();
            return false;
          }
          case 1: {  // the Runouts window: the river report
            const bool at = w->browser().path() == river && !w->browser().loading() &&
                            vb.get_plo_hand_layout() == 3 && vb.get_grid_cells()->row_count() == 52;
            if (!at && st->in_phase() < 120) return false;
            st->need(at, "Browser at " + river + " on Key cards");
            if (!rc || !rc->visible()) {
              st->plo->refresh_menus();
              st->need(st->plo->menu_state("analysis.runouts").enabled, "Analysis > Runouts enabled for PLO");
              st->plo->command("analysis.runouts");
              st->next();
              return false;
            }
            st->next();
            return false;
          }
          case 2: {
            const bool ready = rc && rw && rc->visible() && !rc->window_model().loading() && rw->get_has_report();
            if (!ready && st->in_phase() < 200) return false;
            st->need(ready, "the Runouts window shows a report");
            if (!ready) return finish("no runouts report");
            const auto rep = rc->window_model().report();
            int avail = 0;
            for (const auto& r : rep->rows) avail += r.available;
            st->need(rep->template_path == chance + "/D*", "template " + chance + "/D* (" + rep->template_path + ")");
            st->need(avail == 48, "48 river cards (" + std::to_string(avail) + ")");
            st->need(!rw->get_focus_available() && !rw->get_focus_on(), "no pin: no Focus chip");
            // Pin a Key cards card (a plain click).
            const auto& g = views.plo_state().key_cards().grid();
            for (int k = 0; k < int(g.cells.size()); ++k)
              if (g.cells[size_t(k)].state == gs::app::CellState::kInRange && !g.cell_keys[size_t(k)].empty()) {
                st->cell = k;
                st->key = g.cell_keys[size_t(k)];
                st->face = gs::app::card_face(gs::app::key_card_of_cell(k));
                break;
              }
            st->need(st->cell >= 0, "a card in range");
            if (st->cell < 0) return finish("no card in range");
            vb.invoke_cell_clicked(st->cell);
            st->need(views.plo_state().pinned_key() == st->key, "click pins " + st->key);
            st->next();
            return false;
          }
          case 3: {  // the chip offers the pin
            if (!rw->get_focus_available() && st->in_phase() < 40) return false;
            st->need(rw->get_focus_available(), "the pin offers focus");
            // The Key cards cell's own words (its tooltip), as the Browser shows the pin.
            st->need(std::string(rw->get_focus_label()) == "Focus: Hands holding " + st->face,
                     "chip label Focus: Hands holding " + st->face + " (" + std::string(rw->get_focus_label()) + ")");
            st->need(std::string(rw->get_focus_tip()).find("drop out") != std::string::npos, "chip tooltip");
            st->need(rc->focus_offer().key == st->key, "offer key " + st->key);
            st->h.clear_events();
            rw->invoke_focus_toggled();  // the chip
            st->need(rc->focus_on() && rw->get_focus_on(), "the chip turns focus on");
            st->need(st->h.saw_prefix("runouts:focus:on:"), "focus on event");
            st->next();
            return false;
          }
          case 4: {  // filled, one query per card
            const auto& fm = rc->focus_model();
            const bool done = fm.active() && !fm.loading() && fm.total() == 48 && fm.done() == 48;
            if (!done && st->in_phase() < 300) return false;
            st->need(done, "48 focus queries answered (" + std::to_string(fm.done()) + ")");
            st->need(std::string(rw->get_focus_status()) == "48 / 48 cards",
                     "progress caption (" + std::string(rw->get_focus_status()) + ")");
            st->need(!rw->get_focus_loading(), "not loading");
            const auto cells = rw->get_cells();
            int with_count = 0;
            for (size_t i = 0; cells && i < cells->row_count(); ++i) {
              const auto c = *cells->row_data(i);
              if (c.available && std::string(c.detail).find(" hands") != std::string::npos) ++with_count;
            }
            st->need(with_count == 48, "every card's details give its hand count (" + std::to_string(with_count) + ")");
            st->h.shot(rw->window(), "pl7e_runouts_focus_grid.png");
            rw->set_active_tab(1);
            rw->invoke_tab_changed(1);
            st->next();
            return false;
          }
          case 5: {  // the table's Hands column
            if (st->in_phase() < 3) return false;
            st->need(str_at(rw->get_table_columns(), 0) == "Card", "table: Card first");
            st->need(str_at(rw->get_table_columns(), 1) == "Hands", "table: Hands second");
            st->need(str_at(rw->get_table_column_tips(), 1).find("drop out") != std::string::npos,
                     "table: the Hands column's tooltip");
            const auto rows = rw->get_table_rows();
            int counted = 0;
            for (size_t i = 0; rows && i < rows->row_count(); ++i) {
              const auto r = *rows->row_data(i);
              if (r.is_average || !r.values || r.values->row_count() == 0) continue;
              const std::string v(*r.values->row_data(0));
              if (!v.empty() && std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; }))
                ++counted;
            }
            st->need(counted == 48, "table: 48 hand counts (" + std::to_string(counted) + ")");
            st->h.shot(rw->window(), "pl7e_runouts_focus_table.png");
            rw->set_active_tab(0);
            rw->invoke_tab_changed(0);
            // Away: the turn root has no runouts; the focus queries stop (the focus stays on).
            w->browser().go_to("-");
            st->next();
            return false;
          }
          case 6: {
            const bool away = w->browser().path() == "-" && !w->browser().loading() && !rw->get_has_report();
            if (!away && st->in_phase() < 120) return false;
            st->need(away, "the turn root: no runouts report");
            st->need(!rc->focus_model().active(), "away: the focus queries dropped");
            st->need(rc->focus_on(), "away: focus stays on");
            st->need(views.plo_state().pinned_key().empty(), "navigation drops the Browser pin");
            w->browser().go_to(chance);
            st->next();
            return false;
          }
          case 7: {  // back: refocused
            const auto& fm = rc->focus_model();
            const bool done = rw->get_has_report() && fm.active() && !fm.loading() && fm.done() == 48;
            if (!done && st->in_phase() < 300) return false;
            st->need(done, "back at " + chance + ": refocused (" + std::to_string(fm.done()) + ")");
            st->need(fm.target().key == st->key, "the latched group");
            st->h.clear_events();
            rw->invoke_focus_toggled();
            st->need(!rc->focus_on() && !rw->get_focus_on(), "the chip turns focus off");
            st->need(!rw->get_focus_available(), "no pin: the chip goes");
            st->need(!rc->focus_model().active(), "off: no focus queries");
            st->need(st->h.saw("runouts:focus:off"), "focus off event");
            const auto cells = rw->get_cells();
            bool plain = true;
            for (size_t i = 0; cells && i < cells->row_count(); ++i)
              if (std::string(cells->row_data(i)->detail).find(" hands") != std::string::npos) plain = false;
            st->need(plain, "off: the details as before");
            rc->hide();
            // NLHE host: no pinned class, no focus.
            auto* nlhe = st->h.doc;
            if (st->alive(nlhe) && nlhe->runouts())
              st->need(nlhe->views().runout_focus_offer().valid() == nlhe->runouts()->focus_offer().valid(),
                       "NLHE: the controller follows the offer");
            return finish("Runouts focus " + st->face + ": 48 cards, chip / grid / table / away / back / off");
          }
        }
        return finish("unknown phase");
      },
      900);
}

// PL7e review: the other pins and paths of the Focus offer. PLO: a Classes child row (the breadcrumb label, the
// pin's node, membership kept across the rivers), the table's sort column across the focus column, Double Grid's
// second grid (the other seat, which does not act at the target: the caption says so), a drill-in pin after an
// earlier pin (its own label and seat). NLHE host: a pinned class offers "Focus: AKs", fills the Combos column,
// and unpinned the window has no chip.
void add_pl7e_runouts_focus_pins(const std::shared_ptr<PL7e>& st) {
  st->h.add(
      "pl7e-runouts-focus-pins",
      [st] {
        auto* nlhe = st->h.doc;
        auto finish = [&](const std::string& detail) {
          if (st->alive(st->plo)) st->plo->close_now();
          st->plo = nullptr;
          if (st->alive(nlhe) && nlhe->runouts()) {  // the host as it was
            if (nlhe->runouts()->focus_on()) nlhe->runouts()->toggle_focus();
            if (nlhe->views().runout_focus_offer().valid()) nlhe->views().escape();
            nlhe->runouts()->hide();
            if (!st->host_path.empty()) nlhe->workspace()->browser().go_to(st->host_path);
          }
          st->h.record("pl7e-runouts-focus-pins", st->ok, st->ok ? detail : "wrong: " + st->why + " (" + detail + ")");
          return true;
        };
        if (st->h.waited() == 0) {
          st->ok = true;
          st->why.clear();
          st->phase = 0;
          st->phase_tick = 0;
          st->cell = -1;
          st->key.clear();
          st->face.clear();
          st->expect_label.clear();
          st->expect_seat = -1;
          st->host_path.clear();
          st->plo = open_plo_stub(*st);
          if (!st->plo) return finish("no PLO document");
          return false;
        }
        if (st->phase < 10 && !st->alive(st->plo)) {
          st->need(false, "the PLO document stayed open");
          return finish("PLO document closed");
        }
        const std::string chance = "X/X";
        if (st->phase < 10) {
          auto* w = st->plo->workspace();
          const auto& vb = st->plo->window()->global<ViewsBridge>();
          auto& views = st->plo->views();
          RunoutsController* rc = st->plo->runouts();
          RunoutsWindow* rw = (rc && rc->window()) ? &**rc->window() : nullptr;
          auto focus_done = [&] {
            const auto& fm = rc->focus_model();
            return fm.active() && !fm.loading() && fm.total() == 48 && fm.done() == 48;
          };
          switch (st->phase) {
            case 0: {  // solve; the Browser at the chance node X/X on Classes
              if (w->job().state() == gs::api::JobState::kReady) {
                st->plo->command("solver.go");
                return false;
              }
              if (w->job().state() != gs::api::JobState::kFinished) {
                if (st->h.waited() < 200) return false;
                st->need(false, "the stub solve finished");
                return finish("no solution");
              }
              if (w->tab() != gs::app::Tab::kBrowser) {
                st->plo->command("view.tab.browser");
                return false;
              }
              w->browser().go_to(chance);
              st->plo->command("view.hand_layout.classes");
              st->next();
              return false;
            }
            case 1: {  // the Runouts window
              const bool at = w->browser().path() == chance && !w->browser().loading() &&
                              vb.get_plo_hand_layout() == 0 && views.plo_state().table().row_count() > 0 &&
                              views.plo_state().table().row(0).loaded;
              if (!at && st->in_phase() < 150) return false;
              st->need(at, "Browser at " + chance + " on Classes");
              if (!at) return finish("no Classes table at " + chance);
              if (!rc || !rc->visible()) st->plo->command("analysis.runouts");
              const auto r0 = views.plo_state().table().row(0);
              st->expect_label = r0.row ? r0.row->label : std::string();
              if (r0.expandable) vb.invoke_plo_table_expand(0);
              st->next();
              return false;
            }
            case 2: {  // a Classes child row (or the top row of a one-level chain) pins: its breadcrumb label
              const auto& tbl = views.plo_state().table();
              const bool child = tbl.row_count() > 1 && tbl.row(1).loaded && tbl.parent_row(1) == 0;
              const bool one_level = !tbl.row(0).expandable;
              const bool ready = rc && rw && rc->visible() && rw->get_has_report() && (child || one_level);
              if (!ready && st->in_phase() < 200) return false;
              st->need(ready, "the report and the expanded Classes row");
              if (!ready) return finish("no report or child row");
              st->need(!rw->get_focus_available(), "no pin: no Focus chip");
              const int r = child ? 1 : 0;
              const auto vr = tbl.row(r);
              if (child && vr.row) st->expect_label += " · " + vr.row->label;
              st->key = vr.row ? vr.row->key : std::string();
              st->pinned_hands = vr.row ? vr.row->hands : 0;
              vb.invoke_plo_table_row_clicked(r);
              st->need(views.plo_state().pinned_key() == st->key, "the row click pins " + st->key);
              st->next();
              return false;
            }
            case 3: {
              if (!rw->get_focus_available() && st->in_phase() < 40) return false;
              const auto& offer = rc->focus_offer();
              st->need(std::string(rw->get_focus_label()) == "Focus: " + st->expect_label,
                       "Classes row chip: Focus: " + st->expect_label + " (" + std::string(rw->get_focus_label()) + ")");
              st->need(offer.key == st->key && offer.at_path == chance && offer.seat == views.plo_state().seat(),
                       "the offer: the row's key, its node, the hand view's seat");
              // The table sorted by Weight (column 1) keeps Weight when the focus column comes and goes.
              rw->set_active_tab(1);
              rw->invoke_tab_changed(1);
              rw->invoke_table_sort_requested(1);
              st->need(str_at(rw->get_table_columns(), 1) == "Weight" && rw->get_table_sort_column() == 1,
                       "sorted by Weight");
              rw->invoke_focus_toggled();
              st->next();
              return false;
            }
            case 4: {
              if (!focus_done() && st->in_phase() < 300) return false;
              st->need(focus_done(), "Classes row: 48 cards (" + std::to_string(rc->focus_model().done()) + ")");
              int kept = 0;
              bool above = false;
              for (const auto& c : rc->focus_model().cards()) {
                if (!c.done) continue;
                above |= c.hands > st->pinned_hands;
                kept += c.hands > 0;
              }
              st->need(!above, "no card shows more hands than pinned");
              st->need(kept > 40, "the group keeps its hands on most cards (" + std::to_string(kept) + ")");
              st->need(rw->get_table_sort_column() == 2 && str_at(rw->get_table_columns(), 2) == "Weight",
                       "focus on: still sorted by Weight (column " + std::to_string(rw->get_table_sort_column()) + ")");
              rw->invoke_focus_toggled();
              st->need(rw->get_table_sort_column() == 1 && str_at(rw->get_table_columns(), 1) == "Weight",
                       "focus off: still sorted by Weight");
              rw->set_active_tab(0);
              rw->invoke_tab_changed(0);
              // Double Grid on Key cards: the second grid is the other seat's.
              st->plo->command("view.hand_layout.key_cards");
              st->plo->command("view.double_grid");
              st->next();
              return false;
            }
            case 5: {
              const bool ready = vb.get_double_grid() && vb.get_grid2_cells()->row_count() == 52 &&
                                 vb.get_plo_hand_layout() == 3;
              if (!ready && st->in_phase() < 150) return false;
              st->need(ready, "Double Grid on Key cards");
              if (!ready) return finish("no Double Grid");
              int c2 = -1;
              for (size_t i = 0; i < vb.get_grid2_cells()->row_count(); ++i)
                if (vb.get_grid2_cells()->row_data(i)->state == 0) {  // in range
                  c2 = int(i);
                  break;
                }
              st->need(c2 >= 0, "grid 2: a card in range");
              if (c2 < 0) return finish("no card in grid 2");
              st->face = gs::app::card_face(gs::app::key_card_of_cell(c2));
              vb.invoke_grid2_cell_clicked(c2);
              st->expect_seat = views.plo_state().seat() == 0 ? 1 : 0;
              st->next();
              return false;
            }
            case 6: {
              if (st->in_phase() < 3) return false;
              st->need(rw->get_focus_available(), "grid 2: the pin offers focus");
              st->need(std::string(rw->get_focus_label()) == "Focus: Hands holding " + st->face,
                       "grid 2 chip (" + std::string(rw->get_focus_label()) + ")");
              st->need(rc->focus_offer().seat == st->expect_seat, "grid 2: the other seat's group");
              rw->invoke_focus_toggled();
              st->need(rc->focus_on(), "grid 2: focus on");
              st->next();
              return false;
            }
            case 7: {
              if (!focus_done() && st->in_phase() < 300) return false;
              st->need(focus_done(), "grid 2: 48 cards");
              const bool acts = rc->window_model().report() &&
                                rc->window_model().report()->actor == st->expect_seat;
              const bool noted = std::string(rw->get_summary_text()).find("does not act") != std::string::npos;
              st->need(acts != noted, "the caption says when the focused seat does not act (" +
                                          std::string(rw->get_summary_text()) + ")");
              rw->invoke_focus_toggled();
              // Away and back (the pin goes), then a Made x draw drill-in on the first grid.
              w->browser().go_to("X/X/D3h");
              st->next();
              return false;
            }
            case 8: {
              const bool there = w->browser().path() == "X/X/D3h" && !w->browser().loading();
              if (!there && st->in_phase() < 120) return false;
              if (st->in_phase() < 120 && !views.plo_state().pinned_key().empty()) return false;
              st->need(views.plo_state().pinned_key().empty(), "navigation drops the pin");
              w->browser().go_to(chance);
              st->plo->command("view.hand_layout.made_draw");
              st->next();
              return false;
            }
            case 9: {
              const auto& g = views.plo_state().active_grid();
              int cell = -1;
              for (size_t i = 0; i < g.cell_keys.size(); ++i)
                if (!g.cell_keys[i].empty() && g.cells[i].state == gs::app::CellState::kInRange) {
                  cell = int(i);
                  break;
                }
              const bool ready = w->browser().path() == chance && !w->browser().loading() &&
                                 vb.get_plo_hand_layout() == 2 && cell >= 0;
              if (!ready && st->in_phase() < 150) return false;
              st->need(ready, "Made x draw at " + chance);
              if (!ready) return finish("no Made x draw cell");
              vb.invoke_cell_activated(cell);  // double-click: drill in (pins the cell's key)
              const auto& ps = views.plo_state();
              st->need(!ps.pinned_key().empty(), "the drill-in pins");
              const auto offer = views.runout_focus_offer();
              st->need(offer.key == ps.pinned_key() && offer.label == ps.pinned_label() && offer.seat == ps.seat(),
                       "drill-in after a grid 2 pin: its own label (" + offer.label + ") and seat");
              st->need(offer.label.find("Hands holding") == std::string::npos, "not the earlier pin's label");
              st->plo->command("view.double_grid");
              rc->hide();
              st->plo->close_now();
              st->plo = nullptr;
              // NLHE host.
              if (!st->alive(nlhe) || !nlhe->runouts()) {
                st->need(false, "NLHE host document alive");
                return finish("no NLHE host");
              }
              st->host_path = nlhe->workspace()->browser().path();
              if (nlhe->views().runout_focus_offer().valid()) nlhe->views().escape();
              nlhe->workspace()->browser().go_to("X/B18/C/D8d");
              st->next();
              return false;
            }
          }
        }
        // ---- NLHE host ----
        if (!st->alive(nlhe) || !nlhe->runouts()) {
          st->need(false, "NLHE host document alive");
          return finish("NLHE host closed");
        }
        auto* nw = nlhe->workspace();
        const auto& nb = nlhe->window()->global<ViewsBridge>();
        RunoutsController* nrc = nlhe->runouts();
        RunoutsWindow* nrw = nrc->window() ? &**nrc->window() : nullptr;
        switch (st->phase) {
          case 10: {
            const bool at = nw->browser().path() == "X/B18/C/D8d" && !nw->browser().loading();
            if (!at && st->in_phase() < 150) return false;
            st->need(at, "NLHE Browser at X/B18/C/D8d");
            if (!at) return finish("NLHE: no turn node");
            if (!nrc->visible()) nlhe->command("analysis.runouts");
            st->next();
            return false;
          }
          case 11: {
            const bool ready = nrw && nrc->visible() && !nrc->window_model().loading() && nrw->get_has_report();
            if (!ready && st->in_phase() < 200) return false;
            st->need(ready, "NLHE: the Runouts window shows a report");
            if (!ready) return finish("NLHE: no runouts report");
            st->need(!nrw->get_focus_available(), "NLHE without a pin: no chip");
            st->need(str_at(nrw->get_table_columns(), 1) == "Weight", "NLHE without focus: the table as before");
            nb.invoke_cell_clicked(1);  // AKs
            st->next();
            return false;
          }
          case 12: {
            if (st->in_phase() < 3) return false;
            st->need(nrw->get_focus_available(), "NLHE: a pinned class offers focus");
            st->need(std::string(nrw->get_focus_label()) == "Focus: AKs",
                     "NLHE chip: Focus: AKs (" + std::string(nrw->get_focus_label()) + ")");
            nrw->invoke_focus_toggled();
            st->need(nrc->focus_on(), "NLHE: focus on");
            st->next();
            return false;
          }
          case 13: {
            const auto& fm = nrc->focus_model();
            const bool done = fm.active() && !fm.loading() && fm.total() > 0 && fm.done() == fm.total();
            if (!done && st->in_phase() < 300) return false;
            st->need(done, "NLHE: every card answered");
            nrw->set_active_tab(1);
            nrw->invoke_tab_changed(1);
            st->next();
            return false;
          }
          case 14: {
            if (st->in_phase() < 3) return false;
            st->need(str_at(nrw->get_table_columns(), 1) == "Combos", "NLHE: the Combos column");
            st->need(str_at(nrw->get_table_column_tips(), 1).find("combos") != std::string::npos,
                     "NLHE: the Combos column's tooltip");
            st->h.shot(nrw->window(), "pl7e_runouts_focus_nlhe.png");
            nrw->set_active_tab(0);
            nrw->invoke_tab_changed(0);
            nrw->invoke_focus_toggled();
            nb.invoke_cell_clicked(1);  // unpin
            st->need(!nrc->focus_on() && !nrw->get_focus_available(), "NLHE: off and unpinned: no chip");
            return finish("Classes child row / sort / grid 2 seat / drill-in / NLHE AKs");
          }
        }
        return finish("unknown phase");
      },
      1500);
}

void add_pl7e_steps(const GateHooks& h) {
  auto st = std::make_shared<PL7e>();
  st->h = h;

  h.add(
      "pl7e-key-cards",
      [st] {
        auto finish = [&](const std::string& detail) {
          if (st->alive(st->plo)) st->plo->close_now();
          st->plo = nullptr;
          st->h.record("pl7e-key-cards", st->ok, st->ok ? detail : "wrong: " + st->why + " (" + detail + ")");
          return true;
        };
        if (st->h.waited() == 0) {
          st->ok = true;
          st->why.clear();
          st->phase = 0;
          st->phase_tick = 0;
          // A PLO4 turn root (the chooser's default) on the deterministic stub engine, small ranges.
          auto doc = gs::app::new_game_document(gs::app::GameKind::kPloHeadsUpPostflop);
          if (!doc) {
            st->need(false, "new_game_document(kPloHeadsUpPostflop)");
            return finish("no PLO document");
          }
          doc->engine = gs::app::SpotDocument::Engine{"hu_postflop_omaha_stub", 1, gs::api::Performance::kBalanced, "{}"};
          json sj = json::parse(doc->spot_json, nullptr, false);
          if (sj.is_object() && sj.contains("seats") && sj["seats"].is_array() && sj["seats"].size() == 2) {
            sj["seats"][0]["range"] = "AA**,KK**,QQ**";
            sj["seats"][1]["range"] = "AA**,KK**,JJ**";
            doc->spot_json = sj.dump();
          }
          auto& model = st->h.app->model();
          const auto old_customize = model.customize_env;
          model.customize_env = [old_customize](gs::app::WorkspaceEnv& e) {
            if (old_customize) old_customize(e);
            e.engine_id = "hu_postflop_omaha_stub";
          };
          st->plo = st->h.app->open_spot_document(std::move(*doc));
          model.customize_env = old_customize;
          if (!st->alive(st->plo)) {
            st->need(false, "opened the PLO4 document");
            return finish("no PLO document");
          }
          st->plo->command("tree.build");
          return false;
        }
        if (!st->alive(st->plo)) {
          st->need(false, "the PLO document stayed open");
          return finish("PLO document closed");
        }
        auto* w = st->plo->workspace();
        const auto& vb = st->plo->window()->global<ViewsBridge>();
        auto& views = st->plo->views();
        switch (st->phase) {
          case 0: {  // build, solve, Browser
            if (w->job().state() == gs::api::JobState::kReady) {
              st->plo->command("solver.go");
              return false;
            }
            if (w->job().state() != gs::api::JobState::kFinished) {
              if (st->h.waited() < 200) return false;
              st->need(false, "the stub solve finished");
              return finish("no solution");
            }
            if (w->tab() != gs::app::Tab::kBrowser) {
              st->plo->command("view.tab.browser");
              return false;
            }
            if (vb.get_plo_table_rows()->row_count() == 0 && st->in_phase() < 200) return false;
            st->need(vb.get_is_omaha(), "ViewsBridge.is-omaha");
            st->need(vb.get_plo_key_cards_enabled(), "Key cards tab enabled at the turn root");
            st->plo->refresh_menus();
            st->need(st->plo->menu_state("view.hand_layout.key_cards").enabled, "View > Hand Layout > Key Cards enabled");
            st->need(st->plo->menus().has_shortcut("view.hand_layout.key_cards"), "Key Cards carries its shortcut");
            const auto cmd = find_shell_command("view.hand_layout.key_cards");
            st->need(cmd && cmd->shortcut.key == "Digit4" && cmd->shortcut.primary && cmd->shortcut.control &&
                         !cmd->shortcut.alt && !cmd->shortcut.shift,
                     "Key Cards is Ctrl-Cmd-4");
            if (cmd) st->h.chord(st->plo->window()->window(), cmd->shortcut);
            st->next();
            return false;
          }
          case 1: {  // the grid
            if ((vb.get_plo_hand_layout() != 3 || vb.get_grid_cells()->row_count() != 52) && st->in_phase() < 80) {
              // The shortcut did not reach the window in time: the menu command is the same path.
              if (st->in_phase() == 40 && vb.get_plo_hand_layout() != 3) {
                st->need(false, "Ctrl-Cmd-4 switched to Key cards");
                st->plo->command("view.hand_layout.key_cards");
              }
              return false;
            }
            st->need(vb.get_plo_hand_layout() == 3, "Key cards layout active");
            st->need(vb.get_grid_cells()->row_count() == 52, "52 cells");
            st->need(vb.get_grid_columns() == 13, "13 columns");
            st->need(vb.get_grid_row_labels()->row_count() == 4, "suit label strip (4)");
            st->need(vb.get_grid_col_labels()->row_count() == 13, "rank label strip (13)");
            st->plo->refresh_menus();
            st->need(st->plo->menu_state("view.hand_layout.key_cards").checked.value_or(false), "Key Cards checked");
            const auto& g = views.plo_state().key_cards().grid();
            const auto& node = views.plo_state().node();
            int blocked = 0;
            for (const auto& c : g.cells) blocked += c.state == gs::app::CellState::kBlocked;
            st->need(blocked == int(node.header.board.size()), "board cards dead (" + std::to_string(blocked) + ")");
            for (int k = 0; k < int(g.cells.size()); ++k)
              if (g.cells[size_t(k)].state == gs::app::CellState::kInRange && !g.cell_keys[size_t(k)].empty()) {
                st->cell = k;
                st->key = g.cell_keys[size_t(k)];
                st->face = gs::app::card_face(gs::app::key_card_of_cell(k));
                break;
              }
            st->need(st->cell >= 0, "a card in range");
            if (st->cell < 0) return finish("no card in range");
            st->h.shot(st->plo->window()->window(), "pl7e_key_cards.png");
            // The corner follows the action filter: a chip moves it to that action, Esc (which clears the chips)
            // back to the most aggressive action.
            const std::vector<int> def = gs::app::key_cards_corner_actions(node, {});
            st->need(views.plo_state().key_cards().corner_actions() == def, "corner: the most aggressive action");
            st->need(def.size() == 1 && node.header.actions.size() >= 2, "two actions or more at the turn root");
            if (def.size() == 1 && node.header.actions.size() >= 2) {
              st->other_action = def[0] == 0 ? 1 : 0;
              st->def_corners = corners(vb.get_grid_cells());
              vb.invoke_action_clicked(st->other_action, false);
              st->need(views.plo_state().key_cards().corner_actions() == std::vector<int>{st->other_action},
                       "chip: the corner shows the chip's action");
              st->other_corners = corners(vb.get_grid_cells());
              for (int i = 0; i < 3 && views.plo_state().key_cards().corner_actions() != def; ++i) views.escape();
              st->need(views.plo_state().key_cards().corner_actions() == def,
                       "Esc clears the chip: the corner is back on the most aggressive action");
              st->need(views.plo_state().action_filter().empty(), "Esc clears the PLO action filter");
              st->need(corners(vb.get_grid_cells()) == st->def_corners, "Esc: the corners are back");
            }
            vb.invoke_cell_hovered(st->cell);
            st->next();
            return false;
          }
          case 2: {  // hover lists the card's hands; click pins
            const auto* row = views.plo_state().key_cards().row_for_cell(st->cell);
            if (vb.get_plo_hands_total() == 0 && st->in_phase() < 80) return false;
            st->need(views.plo_state().detail_within() == st->key, "hover: the Hands tab lists " + st->key);
            st->need(row && vb.get_plo_hands_total() == int(row->hands), "hover: the card's hand count");
            vb.invoke_cell_clicked(st->cell);
            vb.invoke_cell_hovered(-1);
            st->need(views.plo_state().pinned_key() == st->key, "click pins the card");
            st->need(views.plo_state().detail_within() == st->key, "the pin keeps the card's hands");
            st->need(st->typed_filter().empty(), "a plain click does not filter");
            vb.invoke_cell_toggled(st->cell);  // ⇧-click: a plain click on Key cards (unpins the pinned card)
            st->need(st->typed_filter().empty(), "Shift-click does not filter");
            st->need(views.plo_state().pinned_key().empty(), "Shift-click on the pinned card unpins it");
            st->h.clear_events();
            vb.invoke_cell_command_clicked(st->cell);  // ⌘-click
            st->next();
            return false;
          }
          case 3: {  // ⌘-click filtered; the context menu
            const std::string with = "{" + gs::app::card_name(gs::app::key_card_of_cell(st->cell)) + "***}";
            st->need(st->typed_filter() == with, "Cmd-click: filter " + with + " (got " + st->typed_filter() + ")");
            st->need(st->h.saw_prefix("key-card-filter:with:"), "Cmd-click event");
            // The menu of another card in range: Filter to hands holding / without, Copy row (TSV).
            const auto& g = views.plo_state().key_cards().grid();
            int other = -1;
            for (int k = 0; k < int(g.cells.size()); ++k)
              if (k != st->cell && g.cells[size_t(k)].state == gs::app::CellState::kInRange) other = k;
            if (other < 0 && st->in_phase() < 40) return false;  // the filtered grid is on its way
            vb.invoke_context_cell(other >= 0 ? other : st->cell);
            const int mc = other >= 0 ? other : st->cell;
            const std::string mface = gs::app::card_face(gs::app::key_card_of_cell(mc));
            st->need(menu_has(vb.get_menu_select(), "plo.key_card_with", "Filter to hands holding " + mface, true),
                     "menu: Filter to hands holding " + mface);
            st->need(menu_has(vb.get_menu_select(), "plo.key_card_without", "Filter to hands without " + mface, true),
                     "menu: Filter to hands without " + mface);
            st->need(menu_has(vb.get_menu_copy(), "plo.key_card_tsv", "Copy row (TSV)", true), "menu: Copy row (TSV)");
            st->h.clear_events();
            vb.invoke_cell_menu("plo.key_card_tsv");
            st->need(st->h.saw_prefix("copied:Card\t%Range\tHands"), "Copy row (TSV) put the row on the clipboard");
            st->other_cell = other;
            if (other >= 0) {
              vb.invoke_cell_menu("plo.key_card_without");
              const std::string without =
                  "(" + with + ") && !{" + gs::app::card_name(gs::app::key_card_of_cell(other)) + "***}";
              st->need(st->typed_filter() == without, "menu: filter " + without + " (got " + st->typed_filter() + ")");
            }
            st->next();
            return false;
          }
          case 4: {  // the card filtered out is "not in range": its menu cannot filter
            if (st->other_cell >= 0) {
              const auto& g = views.plo_state().key_cards().grid();
              const bool nir = size_t(st->other_cell) < g.cells.size() &&
                               g.cells[size_t(st->other_cell)].state == gs::app::CellState::kNotInRange;
              if (!nir && st->in_phase() < 80) return false;  // the filtered grid is on its way
              st->need(nir, "the card filtered out is not in range");
              vb.invoke_context_cell(st->other_cell);
              const std::string oface = gs::app::card_face(gs::app::key_card_of_cell(st->other_cell));
              st->need(menu_has(vb.get_menu_select(), "plo.key_card_with", "Filter to hands holding " + oface, false),
                       "not in range: Filter to hands holding " + oface + " disabled");
              st->need(menu_has(vb.get_menu_select(), "plo.key_card_without", "Filter to hands without " + oface, false),
                       "not in range: Filter to hands without " + oface + " disabled");
              st->need(menu_has(vb.get_menu_copy(), "plo.key_card_tsv", "Copy row (TSV)", false),
                       "not in range: Copy row (TSV) disabled");
            }
            vb.invoke_command("explorer.clear");
            // The non-acting seat in the first grid, so Double Grid's second grid is the actor's (strategy corners).
            // (The grid seat as the VIEW menu's seat entries set it; PLO has no menu entry for it yet.)
            const int actor = views.plo_state().node().header.actor;
            w->browser().set_grid({gs::app::GridSelection::Kind::kSeat, actor == 0 ? 1 : 0});
            st->plo->command("view.double_grid");
            st->next();
            return false;
          }
          case 5: {  // Double Grid: Key cards on both sides
            const bool ready = vb.get_double_grid() && vb.get_grid2_cells()->row_count() == 52 &&
                               (st->def_corners.empty() || corners(vb.get_grid2_cells()) == st->def_corners);
            if (!ready && st->in_phase() < 120) return false;
            st->need(vb.get_double_grid(), "Double Grid on");
            st->need(vb.get_grid2_cells()->row_count() == 52, "the second grid shows Key cards (52 cells)");
            st->need(vb.get_grid2_row_labels()->row_count() == 4 && vb.get_grid2_col_labels()->row_count() == 13,
                     "the second grid's label strips");
            if (!st->def_corners.empty() && st->other_action >= 0) {
              // The second grid (the actor) follows the chips too.
              st->need(corners(vb.get_grid2_cells()) == st->def_corners, "grid 2: the most aggressive action's corners");
              vb.invoke_action_clicked(st->other_action, false);
              st->need(corners(vb.get_grid2_cells()) == st->other_corners, "grid 2: a chip moves its corners");
              vb.invoke_filter_cleared();
              st->need(corners(vb.get_grid2_cells()) == st->def_corners, "grid 2: Clear moves them back");
            }
            st->h.shot(st->plo->window()->window(), "pl7e_key_cards_double.png");
            st->plo->command("view.double_grid");
            w->browser().set_grid({});
            // NLHE: no PLO hand view, no Key cards.
            auto* nlhe = st->h.doc;
            st->need(st->alive(nlhe), "NLHE host document alive");
            if (st->alive(nlhe)) {
              const auto& nb = nlhe->window()->global<ViewsBridge>();
              st->need(!nb.get_is_omaha(), "NLHE is-omaha false");
              st->need(!nb.get_plo_key_cards_enabled(), "NLHE Key cards off");
              nlhe->refresh_menus();
              st->need(!nlhe->menu_state("view.hand_layout.key_cards").enabled, "NLHE: Key Cards menu item disabled");
              st->need(nb.get_grid_cells()->row_count() == 169, "NLHE grid keeps 169 cells");
            }
            return finish("Key cards " + st->face +
                          ": 52 cells, chip / Esc corner, hover / pin / Shift-click / Cmd-click / menu / Copy row / "
                          "Double Grid");
          }
        }
        return finish("unknown phase");
      },
      600);
  add_pl7e_runouts_focus(st);
  add_pl7e_runouts_focus_pins(st);
}

const GateStepRegistration kGateSteps(2650, "pl7e", add_pl7e_steps);

}  // namespace

}  // namespace isolver
