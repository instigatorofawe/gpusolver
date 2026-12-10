// U10 gate steps: runouts window (13x4 grid, metrics, filters, shortlists, sortable Table tab with pinned
// Average row and TSV copy, click-to-jump), card-picker colouring by a metric (off by default), Browser
// top-right boxes (Frequencies vs one combo, Frequency across runouts), View ▸ Line Frequency Overlay,
// and View ▸ Runout Strip, plus light & dark screenshots of every new screen.
#include "gate_steps.hpp"

#include <memory>
#include <string>
#include <vector>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/runouts_model.hpp"
#include "browser_views.hpp"
#include "document.hpp"
#include "runouts_controller.hpp"

namespace isolver {

namespace {

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

struct U10State {
  bool was_dark = false;
  std::string turn_path = "X/B18/C/D8d";
  std::string river_path = "X/B18/C/D8d/B68/C/D5c";
  std::string sub_a;
  std::string target_jump_path;
  std::string strip_jump_path;
  std::string saved_clipboard;
  int ev_picker_idx = -1;
  int ev_strip_idx = -1;
  int strip_first_card_before = -1;
  bool ok = false;
  std::string detail;
};

}  // namespace

void add_u10_steps(const GateHooks& h) {
  auto st = std::make_shared<U10State>();
  Document* doc = h.doc;  // the solved S3_QsJh2h document
  auto add = [fn = h.add](std::string name, std::function<bool()> step, int max_ticks = 25) {
    fn(std::move(name), std::move(step), max_ticks);
  };
  auto record = h.record;
  auto shot = h.shot;
  auto waited = h.waited;

  auto runouts = [doc]() -> RunoutsController* { return doc ? doc->runouts() : nullptr; };
  auto rwin = [runouts]() -> RunoutsWindow* {
    auto* r = runouts();
    return (r && r->window()) ? &**r->window() : nullptr;
  };
  auto set_theme = [doc, rwin](bool dark) {
    const ThemeId id = dark ? ThemeId::Dark : ThemeId::Light;
    if (doc) doc->window()->global<ThemeState>().set_id(id);
    if (auto* w = rwin()) w->global<ThemeState>().set_id(id);
  };

  // ---- 1. Prepare Browser at Turn node X/B18/C/D8d (solved S3_QsJh2h) and test Line Frequency Overlay.
  add("u10-prep-turn", [=] {
    if (!doc || !doc->workspace()) return true;
    st->was_dark = doc->window()->global<ThemeState>().get_id() == ThemeId::Dark;
    set_theme(false);
    doc->command("view.tab.browser");
    doc->browser().go_to(st->turn_path);
    return true;
  }, 10);

  add("u10-line-freq-enable", [=] {
    if (!doc || doc->browser().loading() || doc->browser().path() != st->turn_path) return false;
    auto* rc = runouts();
    if (!rc || rc->browser_model().loading()) return false;
    if (waited() < 2) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const bool init_off = !vb.get_show_line_freq() && !doc->menu_state("view.line_freq_overlay").checked.value_or(false);
    const bool menu_en = doc->menu_state("view.line_freq_overlay").enabled;
    st->ok = init_off && menu_en;
    st->detail = "init_off=" + std::to_string(init_off) + ", menu_en=" + std::to_string(menu_en);
    doc->command("view.line_freq_overlay");
    return true;
  }, 30);

  add("u10-line-freq-check-light", [=] {
    if (!doc || doc->browser().loading()) return false;
    if (waited() < 2) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const bool on = vb.get_show_line_freq() && doc->menu_state("view.line_freq_overlay").checked.value_or(false);
    const auto boxes = doc->window()->get_line_boxes();
    int boxes_with_freq = 0;
    std::string root_freq;
    if (boxes) {
      for (size_t i = 0; i < boxes->row_count(); ++i) {
        if (auto b = boxes->row_data(i)) {
          const std::string lf(b->line_freq_text);
          if (!lf.empty()) ++boxes_with_freq;
          if (i == 0) root_freq = lf;
        }
      }
    }
    const bool pass = st->ok && on && boxes_with_freq >= 2 && root_freq == "100%";
    st->ok = pass;
    st->detail += ", on=" + std::to_string(on) + ", boxes_with_freq=" + std::to_string(boxes_with_freq) +
                  ", root='" + root_freq + "'";
    shot(doc->window()->window(), "u10_line_freq_light.png");
    set_theme(true);
    return true;
  }, 25);

  add("u10-line-freq-shot-dark", [=] {
    if (waited() < 2) return false;
    shot(doc->window()->window(), "u10_line_freq_dark.png");
    set_theme(false);
    doc->command("view.line_freq_overlay");
    return true;
  }, 15);

  add("u10-line-freq-off", [=] {
    if (waited() < 2) return false;
    const auto& vb = doc->window()->global<ViewsBridge>();
    const bool off_again = !vb.get_show_line_freq() && !doc->menu_state("view.line_freq_overlay").checked.value_or(false);
    record("u10-line-freq-overlay", st->ok && off_again,
           st->detail + ", toggled_off=" + std::to_string(off_again));
    return true;
  }, 15);

  // ---- 2. Browser top-right boxes: Box #1 (Frequencies vs one combo) and Box #2 (Frequency across runouts).
  add("u10-boxes-hover-1", [=] {
    if (!doc || doc->browser().loading()) return false;
    auto& vb = doc->window()->global<ViewsBridge>();
    vb.invoke_cell_hovered(0);  // AA
    return true;
  }, 15);

  add("u10-boxes-hover-2", [=] {
    if (waited() < 2) return false;
    auto& vb = doc->window()->global<ViewsBridge>();
    st->sub_a = std::string(vb.get_combo_box_subtitle());
    const bool box1_a = vb.get_combo_box_has_data() && st->sub_a.starts_with("vs ") &&
                        vb.get_combo_box_rows()->row_count() > 0;
    st->ok = box1_a;
    st->detail = "box1_a='" + st->sub_a + "' (" + std::to_string(vb.get_combo_box_rows()->row_count()) + " rows)";
    vb.invoke_cell_hovered(1);  // AKs
    return true;
  }, 15);

  add("u10-boxes-check-and-click", [=] {
    if (waited() < 2) return false;
    auto* rc = runouts();
    if (!rc || rc->browser_model().loading()) return false;
    auto& vb = doc->window()->global<ViewsBridge>();
    const std::string sub_b(vb.get_combo_box_subtitle());
    const bool box1_b = vb.get_combo_box_has_data() && sub_b.starts_with("vs ") && sub_b != st->sub_a &&
                        vb.get_combo_box_rows()->row_count() > 0;
    const std::string rsub(vb.get_runout_box_subtitle());
    const bool box2 = vb.get_runout_box_has_data() && rsub.find("Turn") != std::string::npos &&
                      vb.get_runout_box_rows()->row_count() > 0;
    st->ok = st->ok && box1_b && box2;
    st->detail += ", box1_b='" + sub_b + "', box2='" + rsub + "' (" +
                  std::to_string(vb.get_runout_box_rows()->row_count()) + " rows)";
    // Click Box #2 via its ViewsProbe slot (kFrameRunouts = 71) to open RunoutsWindow.
    const auto probes = vb.get_probes();
    if (probes && size_t(views_slot::kFrameRunouts) < probes->row_count()) {
      const auto r = *probes->row_data(views_slot::kFrameRunouts);
      if (r.width > 0 && r.height > 0) click(doc->window()->window(), r.x + r.width / 2, r.y + r.height / 2);
      else vb.invoke_runout_box_clicked();
    } else {
      vb.invoke_runout_box_clicked();
    }
    return true;
  }, 25);

  add("u10-boxes-opened-runouts", [=] {
    auto* rc = runouts();
    auto* w = rwin();
    if (!rc || !w || !rc->visible() || rc->window_model().loading()) {
      if (waited() < 35) return false;
    }
    const bool opened = rc && w && rc->visible() && w->get_has_report();
    record("u10-top-right-boxes", st->ok && opened,
           st->detail + ", box2_clicked_opened_window=" + std::to_string(opened));
    if (w) w->invoke_close_requested();
    return true;
  }, 40);

  // ---- 3. RunoutsWindow Grid tab: open via analysis.runouts (⇧⌘H), 13x4 cells, averages, metrics, filters.
  add("u10-window-open-cmd", [=] {
    if (waited() < 1) return false;
    const bool menu_en = doc->menu_state("analysis.runouts").enabled;
    st->ok = menu_en;
    doc->command("analysis.runouts");
    return true;
  }, 15);

  add("u10-window-grid-strategy-light", [=] {
    auto* rc = runouts();
    auto* w = rwin();
    if (!rc || !w || !rc->visible() || rc->window_model().loading() || !w->get_has_report()) {
      if (waited() < 40) return false;
      record("u10-runout-window-grid", false, "RunoutsWindow did not load report");
      return true;
    }
    if (waited() < 2) return false;
    const auto cells = w->get_cells();
    const auto savgs = w->get_suit_averages();
    const auto metrics = w->get_metrics();
    int avail = 0, dead = 0;
    bool geom_ok = (cells && cells->row_count() == 52);
    if (cells) {
      for (size_t i = 0; i < cells->row_count(); ++i) {
        const auto c = *cells->row_data(i);
        if (c.col != int(i) / 4 || c.row != int(i) % 4) geom_ok = false;
        if (c.available) ++avail;
        else ++dead;
      }
    }
    const bool has_metrics = metrics && metrics->row_count() >= 5;
    const bool no_unlabeled_pct = std::string(w->get_overall_average().value_text).empty();
    const bool strat_ok = w->get_is_strategy() && geom_ok && avail == 49 && dead == 3 &&
                          savgs && savgs->row_count() == 4 && has_metrics && no_unlabeled_pct;
    st->ok = st->ok && strat_ok;
    st->detail = "52 cells (avail=" + std::to_string(avail) + ", dead=" + std::to_string(dead) +
                 "), suit_avgs=" + std::to_string(savgs ? savgs->row_count() : 0) +
                 ", metrics=" + std::to_string(metrics ? metrics->row_count() : 0);
    shot(w->window(), "u10_runouts_grid_strategy_light.png");
    set_theme(true);
    return true;
  }, 45);

  add("u10-window-grid-strategy-dark", [=] {
    if (waited() < 2) return false;
    if (auto* w = rwin()) {
      shot(w->window(), "u10_runouts_grid_strategy_dark.png");
      set_theme(false);
      w->invoke_metric_selected("ev:0");
    }
    return true;
  }, 15);

  add("u10-window-grid-ev-light", [=] {
    auto* rc = runouts();
    auto* w = rwin();
    if (!w) return true;
    if ((rc && rc->window_model().loading()) || !w->get_show_legend() || w->get_highest_cards()->row_count() != 5) {
      if (waited() < 35) return false;
    }
    if (waited() < 2) return false;
    const bool ev_ok = !w->get_is_strategy() && w->get_show_legend() &&
                       w->get_highest_cards()->row_count() == 5 &&
                       w->get_lowest_cards()->row_count() == 5;
    st->ok = st->ok && ev_ok;
    st->detail += ", ev_heat_legend=" + std::to_string(ev_ok);
    shot(w->window(), "u10_runouts_grid_ev_light.png");
    set_theme(true);
    return true;
  }, 40);

  add("u10-window-grid-ev-dark-and-filters", [=] {
    if (waited() < 2) return false;
    auto* w = rwin();
    if (!w) return true;
    shot(w->window(), "u10_runouts_grid_ev_dark.png");
    set_theme(false);

    // Filter 1: Flush (bit 2 -> hearts on Qs Jh 2h = 11 available hearts).
    w->invoke_filter_tag_toggled(2);
    int flush_matched = 0;
    const auto c1 = w->get_cells();
    for (size_t i = 0; i < c1->row_count(); ++i)
      if (c1->row_data(i)->available && c1->row_data(i)->matched) ++flush_matched;
    const bool flush_ok = w->get_filter_active() && flush_matched == 11;

    // Filter 2: Clear, then text filter "A K" (8 cards).
    w->invoke_filter_cleared();
    w->set_filter_text("A K");
    w->invoke_filter_text_changed("A K");
    int ak_matched = 0;
    const auto c2 = w->get_cells();
    for (size_t i = 0; i < c2->row_count(); ++i)
      if (c2->row_data(i)->available && c2->row_data(i)->matched) ++ak_matched;
    const bool ak_ok = w->get_filter_active() && ak_matched == 8;

    // Clear filter again.
    w->invoke_filter_cleared();
    int all_matched = 0;
    const auto c3 = w->get_cells();
    for (size_t i = 0; i < c3->row_count(); ++i)
      if (c3->row_data(i)->available && c3->row_data(i)->matched) ++all_matched;
    const bool clear_ok = !w->get_filter_active() && all_matched == 49;

    record("u10-runout-window-grid", st->ok && flush_ok && ak_ok && clear_ok,
           st->detail + ", flush=" + std::to_string(flush_matched) + "/11, text_AK=" +
               std::to_string(ak_matched) + "/8, cleared=" + std::to_string(all_matched) + "/49");
    return true;
  }, 20);

  // ---- 4. RunoutsWindow Table tab: pinned Average row, sort, TSV copy, click-to-jump.
  add("u10-window-table-open", [=] {
    auto* w = rwin();
    if (!w) return true;
    w->set_active_tab(1);
    w->invoke_tab_changed(1);
    return true;
  }, 15);

  add("u10-window-table-light", [=] {
    auto* rc = runouts();
    auto* w = rwin();
    if (!w) return true;
    if (rc && rc->window_model().loading()) {
      if (waited() < 35) return false;
    }
    if (waited() < 2) return false;
    const auto cols = w->get_table_columns();
    const auto rows = w->get_table_rows();
    const auto avg = w->get_table_average_row();
    const bool avg_ok = avg.is_average && std::string(avg.label) == "Average";
    const bool rows_ok = cols && cols->row_count() >= 5 && rows && rows->row_count() == 49;

    shot(w->window(), "u10_runouts_table_light.png");
    set_theme(true);

    // Filtered table average weight must reflect the filtered subset (not "100%").
    w->invoke_filter_tag_toggled(2);  // Flush -> 11 hearts
    const auto favg = w->get_table_average_row();
    const std::string favg_w = (favg.values && favg.values->row_count() > 0)
                                   ? std::string(*favg.values->row_data(0))
                                   : std::string();
    const bool filt_weight_ok = favg.is_average && std::string(favg.label) == "Filtered avg (11)" &&
                                !favg_w.empty() && favg_w != "100%";
    w->invoke_filter_cleared();

    // Sort by column 2, verify Average row stays pinned and sort column updates.
    w->invoke_table_sort_requested(2);
    const bool sort_ok = w->get_table_sort_column() == 2 && w->get_table_average_row().is_average;

    // Copy TSV to clipboard and verify contents.
    st->saved_clipboard = std::string(doc->window()->invoke_paste_from_clipboard());
    doc->window()->invoke_copy_to_clipboard("");
    w->invoke_copy_table_requested();
    const std::string tsv(doc->window()->invoke_paste_from_clipboard());
    doc->window()->invoke_copy_to_clipboard(slint::SharedString(st->saved_clipboard));
    const bool tsv_ok = tsv.find("Card\t") == 0 && tsv.find("\nAverage\t") != std::string::npos;

    // Pick a card row different from current turn card to test click-to-jump.
    st->target_jump_path.clear();
    const auto sorted_rows = w->get_table_rows();
    for (size_t i = 0; i < sorted_rows->row_count(); ++i) {
      const auto r = *sorted_rows->row_data(i);
      const std::string p(r.path);
      if (!p.empty() && p != st->turn_path) {
        st->target_jump_path = p;
        break;
      }
    }
    st->ok = avg_ok && rows_ok && filt_weight_ok && sort_ok && tsv_ok && !st->target_jump_path.empty();
    st->detail = "cols=" + std::to_string(cols ? cols->row_count() : 0) +
                 ", rows=" + std::to_string(rows ? rows->row_count() : 0) +
                 ", avg_pinned=" + std::to_string(avg_ok) + ", filt_w='" + favg_w + "'" +
                 ", sort=" + std::to_string(sort_ok) + ", tsv=" + std::to_string(tsv_ok) +
                 ", jump='" + st->target_jump_path + "'";
    return true;
  }, 40);

  add("u10-window-table-dark-and-jump", [=] {
    if (waited() < 2) return false;
    auto* w = rwin();
    if (!w) return true;
    shot(w->window(), "u10_runouts_table_dark.png");
    set_theme(false);
    if (!st->target_jump_path.empty()) w->invoke_card_clicked(slint::SharedString(st->target_jump_path));
    return true;
  }, 15);

  add("u10-window-table-verify-jump", [=] {
    if (!doc || doc->browser().loading()) return false;
    if (waited() < 2) return false;
    const bool jumped = !st->target_jump_path.empty() && doc->browser().path() == st->target_jump_path;
    record("u10-runout-window-table", st->ok && jumped,
           st->detail + ", browser_at='" + doc->browser().path() + "'");
    if (auto* w = rwin()) w->invoke_close_requested();
    return true;
  }, 25);

  // ---- 5. Card-picker colouring by a metric (off by default).
  add("u10-picker-open", [=] {
    if (!doc) return true;
    doc->browser().go_to(st->turn_path);
    return true;
  }, 15);

  add("u10-picker-choose-card", [=] {
    if (!doc || doc->browser().loading() || doc->browser().path() != st->turn_path) return false;
    doc->command("nav.choose_card");
    return true;
  }, 25);

  add("u10-picker-select-ev", [=] {
    auto& nav = doc->window()->global<BrowserNav>();
    if (!nav.get_pick_open() || nav.get_pick_loading()) return false;
    if (waited() < 2) return false;
    const auto labels = nav.get_pick_metric_labels();
    const bool default_off = nav.get_pick_metric_available() && nav.get_pick_metric_index() == 0 &&
                             !nav.get_pick_show_metric() && labels && labels->row_count() >= 4 &&
                             std::string(*labels->row_data(0)) == "Off";
    st->ev_picker_idx = -1;
    if (labels) {
      for (size_t i = 0; i < labels->row_count(); ++i) {
        if (std::string(*labels->row_data(i)).find("EV ") == 0) {
          st->ev_picker_idx = int(i);
          break;
        }
      }
    }
    st->ok = default_off && st->ev_picker_idx > 0;
    st->detail = "default_off=" + std::to_string(default_off) + ", labels=" +
                 std::to_string(labels ? labels->row_count() : 0) + ", ev_idx=" +
                 std::to_string(st->ev_picker_idx);
    if (st->ev_picker_idx > 0) {
      nav.set_pick_metric_index(st->ev_picker_idx);
      nav.invoke_pick_metric_changed(st->ev_picker_idx);
    }
    return true;
  }, 30);

  add("u10-picker-ev-light", [=] {
    auto& nav = doc->window()->global<BrowserNav>();
    if (nav.get_pick_metric_loading() || !nav.get_pick_show_metric()) {
      if (waited() < 30) return false;
    }
    if (waited() < 2) return false;
    const auto vals = nav.get_pick_metric_values();
    const auto descs = nav.get_pick_descriptions();
    int colored = 0, with_suffix = 0;
    if (vals) {
      for (size_t i = 0; i < vals->row_count(); ++i)
        if (!std::string(*vals->row_data(i)).empty()) ++colored;
    }
    if (descs) {
      for (size_t i = 0; i < descs->row_count(); ++i)
        if (std::string(*descs->row_data(i)).find("· EV ") != std::string::npos) ++with_suffix;
    }
    st->ok = st->ok && nav.get_pick_show_metric() && colored == 49 && with_suffix == 49;
    st->detail += ", colored=" + std::to_string(colored) + "/49, hover_suffixes=" +
                  std::to_string(with_suffix) + "/49";
    shot(doc->window()->window(), "u10_picker_metric_light.png");
    set_theme(true);
    return true;
  }, 35);

  add("u10-picker-ev-dark-close", [=] {
    if (waited() < 2) return false;
    shot(doc->window()->window(), "u10_picker_metric_dark.png");
    set_theme(false);
    doc->command("browser.escape");
    return true;
  }, 15);

  add("u10-picker-verify-closed", [=] {
    if (waited() < 1) return false;
    auto& nav = doc->window()->global<BrowserNav>();
    record("u10-card-picker-colouring", st->ok && !nav.get_pick_open(),
           st->detail + ", closed=" + std::to_string(!nav.get_pick_open()));
    return true;
  }, 15);

  // ---- 6. Optional Runout Strip (View ▸ Runout Strip): off by default, metric switch, Rank/Value sort, jump.
  add("u10-strip-enable", [=] {
    auto& vb = doc->window()->global<ViewsBridge>();
    const bool init_off = !vb.get_show_runout_strip() && !doc->menu_state("view.runout_strip").checked.value_or(false);
    const bool menu_en = doc->menu_state("view.runout_strip").enabled;
    st->ok = init_off && menu_en;
    st->detail = "init_off=" + std::to_string(init_off) + ", menu_en=" + std::to_string(menu_en);
    doc->command("view.runout_strip");
    return true;
  }, 15);

  add("u10-strip-switch-metric", [=] {
    auto* rc = runouts();
    auto& vb = doc->window()->global<ViewsBridge>();
    if (!vb.get_show_runout_strip() || !vb.get_strip_has_data() || (rc && rc->browser_model().loading())) {
      if (waited() < 35) return false;
    }
    if (waited() < 2) return false;
    const auto cards = vb.get_strip_cards();
    const auto labels = vb.get_strip_metric_labels();
    st->ev_strip_idx = -1;
    if (labels) {
      for (size_t i = 0; i < labels->row_count(); ++i) {
        if (std::string(*labels->row_data(i)).find("EV ") == 0) {
          st->ev_strip_idx = int(i);
          break;
        }
      }
    }
    st->strip_first_card_before = (cards && cards->row_count() > 0) ? cards->row_data(0)->card : -1;
    const bool initial_ok = vb.get_show_runout_strip() && doc->menu_state("view.runout_strip").checked.value_or(false) &&
                            cards && cards->row_count() == 49 && st->ev_strip_idx >= 0;
    st->ok = st->ok && initial_ok;
    st->detail += ", cards=" + std::to_string(cards ? cards->row_count() : 0) +
                  ", ev_idx=" + std::to_string(st->ev_strip_idx);
    if (st->ev_strip_idx >= 0) {
      vb.set_strip_metric_index(st->ev_strip_idx);
      vb.invoke_strip_metric_changed(st->ev_strip_idx);
      vb.invoke_strip_sort_toggled();
    }
    return true;
  }, 40);

  add("u10-strip-light", [=] {
    auto* rc = runouts();
    auto& vb = doc->window()->global<ViewsBridge>();
    if ((rc && rc->browser_model().loading()) || vb.get_strip_is_strategy()) {
      if (waited() < 35) return false;
    }
    if (waited() < 2) return false;
    const auto cards = vb.get_strip_cards();
    const bool sorted_ok = vb.get_strip_sort_by_value() && !vb.get_strip_is_strategy() &&
                           cards && cards->row_count() == 49;
    st->strip_jump_path.clear();
    if (cards) {
      for (size_t i = 0; i < cards->row_count(); ++i) {
        const std::string p(cards->row_data(i)->path);
        if (!p.empty() && p != st->turn_path) {
          st->strip_jump_path = p;
          break;
        }
      }
    }
    st->ok = st->ok && sorted_ok && !st->strip_jump_path.empty();
    st->detail += ", sorted_by_value=" + std::to_string(sorted_ok) + ", jump='" + st->strip_jump_path + "'";
    shot(doc->window()->window(), "u10_runout_strip_light.png");
    set_theme(true);
    return true;
  }, 40);

  add("u10-strip-dark-and-jump", [=] {
    if (waited() < 2) return false;
    shot(doc->window()->window(), "u10_runout_strip_dark.png");
    set_theme(false);
    auto& vb = doc->window()->global<ViewsBridge>();
    if (!st->strip_jump_path.empty()) vb.invoke_strip_card_clicked(slint::SharedString(st->strip_jump_path));
    return true;
  }, 15);

  add("u10-strip-verify-and-restore", [=] {
    if (!doc || doc->browser().loading()) return false;
    if (waited() < 2) return false;
    const bool jumped = !st->strip_jump_path.empty() && doc->browser().path() == st->strip_jump_path;
    doc->command("view.runout_strip");
    const bool off_again = !doc->window()->global<ViewsBridge>().get_show_runout_strip();
    record("u10-runout-strip", st->ok && jumped && off_again,
           st->detail + ", browser_at='" + doc->browser().path() + "', off_again=" + std::to_string(off_again));
    return true;
  }, 25);

  // ---- 7. Regression coverage: Flop empty state, Follow Browser unpin/re-pin across Turn -> River,
  //         and outer-street Turn card picker from River in % pot units.
  add("u10-reg-flop-open", [=] {
    if (!doc) return true;
    doc->browser().go_to("-");
    return true;
  }, 15);

  add("u10-reg-flop-check", [=] {
    if (!doc || doc->browser().loading() || doc->browser().path() != "-") return false;
    if (waited() < 2) return false;
    doc->command("analysis.runouts");
    auto* w = rwin();
    const bool flop_empty = w && !w->get_has_report() && !std::string(w->get_empty_text()).empty();
    st->ok = flop_empty;
    st->detail = "flop_empty=" + std::to_string(flop_empty);
    // Now navigate to Turn so RunoutsWindow loads Turn template.
    doc->browser().go_to(st->turn_path);
    return true;
  }, 25);

  add("u10-reg-unpin-and-go-river", [=] {
    auto* rc = runouts();
    auto* w = rwin();
    if (!doc || doc->browser().loading() || doc->browser().path() != st->turn_path) return false;
    if (!rc || !w || rc->window_model().loading() || !w->get_has_report()) return false;
    if (std::string(w->get_subtitle()) != "X/B18/C/D*") return false;
    // Unpin Follow Browser and navigate Browser to River (pot 227 vs Turn chance pot 91).
    w->set_follow_browser(false);
    w->invoke_follow_toggled(false);
    doc->browser().go_to(st->river_path);
    return true;
  }, 40);

  add("u10-reg-check-unpinned-then-repin", [=] {
    auto* rc = runouts();
    auto* w = rwin();
    if (!doc || doc->browser().loading() || doc->browser().path() != st->river_path) return false;
    if (!rc || !w || rc->browser_model().loading()) return false;
    if (waited() < 2) return false;
    // Unpinned RunoutsWindow must stay on Turn template while Browser is on River.
    const bool stayed_turn = std::string(w->get_subtitle()) == "X/B18/C/D*";
    st->ok = st->ok && stayed_turn;
    st->detail += ", stayed_turn_unpinned=" + std::to_string(stayed_turn);
    // Re-pin Follow Browser -> must switch to River template with 48 available cards.
    w->set_follow_browser(true);
    w->invoke_follow_toggled(true);
    return true;
  }, 40);

  add("u10-reg-check-repinned-river", [=] {
    auto* rc = runouts();
    auto* w = rwin();
    if (!rc || !w || rc->window_model().loading() || !w->get_has_report()) return false;
    if (std::string(w->get_subtitle()) != "X/B18/C/D8d/B68/C/D*") {
      if (waited() < 35) return false;
    }
    int avail = 0;
    if (const auto cells = w->get_cells()) {
      for (size_t i = 0; i < cells->row_count(); ++i)
        if (cells->row_data(i)->available) ++avail;
    }
    const bool repinned_river = std::string(w->get_subtitle()) == "X/B18/C/D8d/B68/C/D*" && avail == 48;
    st->ok = st->ok && repinned_river;
    st->detail += ", repinned_river=" + std::to_string(repinned_river) + " (avail=" + std::to_string(avail) + ")";
    w->invoke_close_requested();

    // Switch to % pot units and open the OUTER-street Turn card picker while viewing River (pot 227 vs Turn pot 91).
    doc->command("view.units.pct");
    int turn_box = -1;
    const auto boxes = doc->window()->get_line_boxes();
    if (boxes) {
      for (size_t i = 0; i < boxes->row_count(); ++i) {
        if (auto b = boxes->row_data(i)) {
          if (b->kind == 1) {
            turn_box = int(i);
            break;  // first chance box along River line is the Turn deal (X/B18/C)
          }
        }
      }
    }
    if (turn_box >= 0) doc->window()->invoke_line_chance_clicked(turn_box);
    return true;
  }, 45);

  add("u10-reg-outer-picker-select-ev", [=] {
    auto& nav = doc->window()->global<BrowserNav>();
    if (!nav.get_pick_open() || nav.get_pick_loading()) return false;
    if (waited() < 2) return false;
    const auto labels = nav.get_pick_metric_labels();
    int ev_idx = -1;
    if (labels) {
      for (size_t i = 0; i < labels->row_count(); ++i) {
        if (std::string(*labels->row_data(i)).find("EV ") == 0) {
          ev_idx = int(i);
          break;
        }
      }
    }
    if (ev_idx > 0) {
      nav.set_pick_metric_index(ev_idx);
      nav.invoke_pick_metric_changed(ev_idx);
    }
    return true;
  }, 30);

  add("u10-reg-outer-picker-verify-pot", [=] {
    auto& nav = doc->window()->global<BrowserNav>();
    if (nav.get_pick_metric_loading() || !nav.get_pick_show_metric()) {
      if (waited() < 35) return false;
    }
    if (waited() < 2) return false;
    const auto vals = nav.get_pick_metric_values();
    int colored = 0;
    if (vals) {
      for (size_t i = 0; i < vals->row_count(); ++i)
        if (!std::string(*vals->row_data(i)).empty()) ++colored;
    }
    // Check 8d's formatted % pot value: OOP EV ~45 / Turn pot 91 ≈ 50% (NOT ~20% from River pot 227!).
    const int c8d = *gs::app::parse_card("8d");
    const std::string v8d = (vals && size_t(c8d) < vals->row_count()) ? std::string(*vals->row_data(size_t(c8d))) : "";
    double pct_val = 0.0;
    try {
      pct_val = std::stod(v8d);
    } catch (...) {
      pct_val = 0.0;
    }
    const bool outer_ok = nav.get_pick_show_metric() && colored == 49 && pct_val > 35.0 && pct_val < 65.0;
    doc->command("browser.escape");
    doc->command("view.units.chips");
    set_theme(st->was_dark);
    record("u10-follow-and-outer-picker", st->ok && outer_ok,
           st->detail + ", outer_picker_colored=" + std::to_string(colored) + "/49, 8d_pct='" + v8d + "'");
    return true;
  }, 40);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(1300, "u10", add_u10_steps);

}  // namespace isolver
