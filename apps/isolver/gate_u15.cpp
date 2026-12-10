// U15: browser extras gate steps (EQR, Compare, Strategy+React, real frequency, cell fills + weight modes,
// size grouping, Grid Image export, Copy Node Table, NodeCache + prefetch, line memory, Settings v6).
#include "gate_steps.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "app.hpp"
#include "app/grid_model.hpp"
#include "app/range_explorer.hpp"
#include "app/settings.hpp"
#include "browser_views.hpp"
#include "document.hpp"
#include "file_dialog.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
}

struct U15 {
  GateHooks h;
  Document* A = nullptr;
  gs::app::Settings saved_settings;
  std::unique_ptr<FileDialogs> saved_dialogs;
  fs::path grid_png;
  int cmp_a0 = -1, cmp_b0 = -1;
  uint64_t hits_before = 0, sent_before = 0;

  slint::Window& win() { return A->window()->window(); }
  const ViewsBridge& vb() { return A->window()->global<ViewsBridge>(); }
  ViewsProbeRect probe(int slot) { return views_probe(vb(), slot); }
  bool loading() { return A->browser().loading() || !A->browser().snapshot(); }

  void set_theme(gs::app::UiTheme t) {
    auto s = h.app->settings();
    s.appearance.theme = t;
    h.app->set_settings(s);
  }

  void park_pointer() {
    win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{600.0f, 10.0f}));
  }
};

}  // namespace

void add_u15_steps(const GateHooks& h) {
  auto u = std::make_shared<U15>();
  u->h = h;
  u->A = h.doc;
  auto add = [h](std::string name, std::function<bool()> fn, int max_ticks = 40) {
    h.add(std::move(name), std::move(fn), max_ticks);
  };

  // Prepare: Browser tab at root, Light theme, clean filters; run stub solve if u11 left it at Ready.
  add("u15-prep", [u] {
    if (!u->A || !u->A->workspace()) return true;
    if (u->h.waited() == 0) {
      u->saved_settings = u->h.app->settings();
      u->set_theme(gs::app::UiTheme::kLight);
      u->A->command("view.tab.browser");
      u->A->command("nav.root");
      u->A->command("filter.clear");
      u->A->command("view.mode.strategy");
      // Clear any leftover node locks from earlier gate sections (u11) so u15 weight screenshots stay clean.
      if (!u->A->workspace()->locks_doc().empty()) u->A->workspace()->clear_locks();
      // Move pointer to empty space on the tab bar so no tooltip lingers over screenshots.
      u->park_pointer();
      if (u->A->job().state() == gs::api::JobState::kReady) {
        u->A->command("solver.go");
        return false;
      }
      return true;
    }
    const auto st = u->A->job().state();
    if (st == gs::api::JobState::kRunning || st == gs::api::JobState::kStopping) return false;
    if (u->loading()) return false;
    return true;
  }, 160);

  // 1. EQR view (Light + Dark).
  add("u15-eqr", [u] {
    if (u->h.waited() == 0) {
      u->A->command("view.mode.eqr");
      return false;
    }
    if (u->loading() || u->h.waited() < 3) return false;
    const auto* s = u->A->browser().snapshot();
    const bool mode_ok = u->A->browser().view().mode == gs::app::ViewMode::kEqr;
    const bool heat_ok = u->vb().get_show_heat();
    bool any_corner = false;
    if (s)
      for (const auto& c : s->grid.cells)
        if (c.state == gs::app::CellState::kInRange && !c.corner.empty()) any_corner = true;
    const std::string ro(u->vb().get_graph_readout());
    const bool ro_ok = ro.find("EQR:") != std::string::npos;
    u->h.shot(u->win(), "u15_eqr_light.png");
    u->set_theme(gs::app::UiTheme::kDark);
    u->h.record("u15-eqr", mode_ok && heat_ok && any_corner && ro_ok,
                "EQR mode=" + std::to_string(mode_ok) + " heat=" + std::to_string(heat_ok) +
                    " corner=" + std::to_string(any_corner) + " readout='" + ro + "'");
    return true;
  });
  add("u15-eqr-dark", [u] {
    if (u->h.waited() < 2) return false;
    u->h.shot(u->win(), "u15_eqr_dark.png");
    u->set_theme(gs::app::UiTheme::kLight);
    return true;
  });

  // 2. Compare view + swap button (Light + Dark).
  add("u15-compare", [u] {
    if (u->h.waited() == 0) {
      u->A->command("view.data:compare");
      return false;
    }
    if (u->loading() || u->h.waited() < 3) return false;
    const auto* s = u->A->browser().snapshot();
    const bool show_cmp = u->vb().get_show_compare();
    const bool heat_ok = u->vb().get_show_heat();
    const bool valid_ab = s && s->grid.compare_a >= 0 && s->grid.compare_b >= 0 &&
                          s->grid.compare_a != s->grid.compare_b;
    if (s) {
      u->cmp_a0 = s->grid.compare_a;
      u->cmp_b0 = s->grid.compare_b;
    }
    u->h.shot(u->win(), "u15_compare_light.png");
    const auto swap = u->probe(views_slot::kCompareSwap);
    if (swap.valid()) click(u->win(), swap.cx(), swap.cy());
    u->park_pointer();
    u->h.record("u15-compare", show_cmp && heat_ok && valid_ab && swap.valid(),
                "Compare bar visible, A=" + std::to_string(u->cmp_a0) + " B=" + std::to_string(u->cmp_b0) +
                    " swap=" + std::to_string(swap.valid()));
    return true;
  });
  add("u15-compare-swap", [u] {
    if (u->h.waited() < 2) return false;
    const auto* s = u->A->browser().snapshot();
    const int a1 = s ? s->grid.compare_a : -1;
    const int b1 = s ? s->grid.compare_b : -1;
    const bool swapped = a1 == u->cmp_b0 && b1 == u->cmp_a0;
    // M4 regression: selecting action A's index in ComboBox B must swap and keep both dropdowns distinct.
    const int cur_a = u->vb().get_compare_a_index();
    const int cur_b = u->vb().get_compare_b_index();
    u->vb().set_compare_b_index(cur_a);
    u->vb().invoke_compare_changed(cur_a, cur_a);
    const int after_a = u->vb().get_compare_a_index();
    const int after_b = u->vb().get_compare_b_index();
    const auto* s2 = u->A->browser().snapshot();
    const bool distinct_ok = after_a != after_b && after_a == cur_b && after_b == cur_a && s2 &&
                             s2->grid.compare_a != s2->grid.compare_b;
    u->park_pointer();
    u->set_theme(gs::app::UiTheme::kDark);
    u->h.record("u15-compare-swap", swapped && distinct_ok,
                "after swap A=" + std::to_string(a1) + " B=" + std::to_string(b1) +
                    " dup_b_distinct=" + std::to_string(distinct_ok));
    return true;
  });
  add("u15-compare-dark", [u] {
    if (u->h.waited() < 2) return false;
    u->park_pointer();
    u->h.shot(u->win(), "u15_compare_dark.png");
    u->set_theme(gs::app::UiTheme::kLight);
    return true;
  });

  // 3. Strategy+React view (Light + Dark).
  add("u15-strategy-react", [u] {
    if (u->h.waited() == 0) {
      u->A->command("view.data:strategy_react");
      return false;
    }
    if (u->loading() || u->h.waited() < 3) return false;
    const auto* s = u->A->browser().snapshot();
    const bool mode_ok = u->A->browser().view().mode == gs::app::ViewMode::kStrategyReact;
    const bool has_react = s && s->has_react && s->react && !s->react->empty();
    bool vertical_bands = false;
    if (s)
      for (const auto& b : s->grid.bands)
        if (b.y0 > 0.0f || b.y1 < 1.0f) vertical_bands = true;
    u->h.shot(u->win(), "u15_strategy_react_light.png");
    u->set_theme(gs::app::UiTheme::kDark);
    u->h.record("u15-strategy-react", mode_ok && has_react && vertical_bands,
                "S+R mode=" + std::to_string(mode_ok) + " has_react=" + std::to_string(has_react) +
                    " vertical_subbands=" + std::to_string(vertical_bands));
    return true;
  });
  add("u15-strategy-react-dark", [u] {
    if (u->h.waited() < 2) return false;
    u->h.shot(u->win(), "u15_strategy_react_dark.png");
    u->set_theme(gs::app::UiTheme::kLight);
    u->A->command("view.mode.strategy");
    return true;
  });

  // 4. Real frequency (E2b + U7-b7).
  add("u15-real-freq", [u] {
    if (u->h.waited() == 0) {
      u->A->command("view.freq.real");
      return false;
    }
    if (u->h.waited() < 2) return false;
    const bool is_real = u->A->workspace()->is_on("view.freq.real");
    const std::string heading(u->vb().get_heading());
    const bool head_ok = heading.find("real freq") != std::string::npos;
    const auto acts = u->vb().get_actions();
    const bool box_real = acts && acts->row_count() > 0 &&
                          std::string(acts->row_data(0)->freq_text).find("real") != std::string::npos;
    // Also verify filtered range keeps real frequency (U7-b7).
    u->A->views().filter_edited("AA || KK");
    const auto acts_filt = u->vb().get_actions();
    const bool filt_real = acts_filt && acts_filt->row_count() > 0 &&
                           std::string(acts_filt->row_data(0)->hover_text).find("real ") != std::string::npos;
    u->A->command("filter.clear");
    u->A->command("view.freq.combo");
    u->h.record("u15-real-freq", is_real && head_ok && box_real && filt_real,
                "real=" + std::to_string(is_real) + " heading='" + heading + "' box=" + std::to_string(box_real) +
                    " filtered_real=" + std::to_string(filt_real));
    return true;
  });

  // 5. Weight checkboxes and cell fills (Light + Dark) at a post-action turn node with varied reaches.
  add("u15-weight-modes", [u] {
    if (u->h.waited() == 0) {
      u->A->browser().go_to_input("X/B18/C/D8d");
      u->A->command("browser.option:weight:0");  // Square size by weight
      u->A->command("browser.option:weight:1");  // Normalize squares
      return false;
    }
    if (u->loading() || u->A->browser().path() != "X/B18/C/D8d" || u->h.waited() < 3) return false;
    const auto* s = u->A->browser().snapshot();
    bool square_ok = u->A->browser().appearance().effective_cell_fill() == gs::app::CellFill::kSquareSize &&
                     u->A->browser().appearance().normalize_weights;
    if (s) {
      for (const auto& c : s->grid.cells) {
        if (c.state == gs::app::CellState::kInRange)
          square_ok = square_ok && std::abs(c.fill_w - c.fill_h) < 1e-4f;
      }
    }
    u->h.shot(u->win(), "u15_weights_light.png");
    // M3 regression: View ▸ Cell Fill ▸ Full Cell must uncheck Browser "Square size by weight" checkbox,
    // and clicking Square size again must re-enable it cleanly.
    auto weight0_checked = [&] {
      const auto opts = u->vb().get_options();
      if (!opts) return false;
      for (size_t i = 0; i < opts->row_count(); ++i)
        if (opts->row_data(i)->id == "browser.option:weight:0") return opts->row_data(i)->checked;
      return false;
    };
    const bool sq_checked_before = weight0_checked();
    u->A->command("view.cell.full");
    const bool sq_unchecked_after_full =
        !weight0_checked() && u->A->browser().appearance().effective_cell_fill() == gs::app::CellFill::kFull;
    u->A->command("browser.option:weight:0");
    const bool sq_rechecked =
        weight0_checked() && u->A->browser().appearance().effective_cell_fill() == gs::app::CellFill::kSquareSize;
    // Also verify Bar width and Opacity modes.
    u->A->command("browser.option:weight:2");  // Bar width by weight
    const bool bar_ok = u->A->browser().appearance().effective_cell_fill() == gs::app::CellFill::kBarWidth;
    u->A->command("view.cell.opacity");
    const bool opa_ok = u->A->browser().appearance().effective_cell_fill() == gs::app::CellFill::kOpacity;
    // Switch back to Square + Normalize for dark capture.
    auto st = u->h.app->settings();
    st.appearance.cell_fill = gs::app::CellFill::kSquareSize;
    st.appearance.normalize_weights = true;
    st.appearance.theme = gs::app::UiTheme::kDark;
    u->h.app->set_settings(st);
    u->h.record("u15-weight-modes",
                square_ok && sq_checked_before && sq_unchecked_after_full && sq_rechecked && bar_ok && opa_ok,
                "square+norm=" + std::to_string(square_ok) +
                    " menu_sync=" + std::to_string(sq_checked_before && sq_unchecked_after_full && sq_rechecked) +
                    " bar=" + std::to_string(bar_ok) + " opacity=" + std::to_string(opa_ok));
    return true;
  });
  add("u15-weights-dark", [u] {
    if (u->h.waited() < 2) return false;
    u->h.shot(u->win(), "u15_weights_dark.png");
    auto st = u->h.app->settings();
    st.appearance.cell_fill = gs::app::CellFill::kRangeHeight;
    st.appearance.fill_by_weight = true;
    st.appearance.normalize_weights = false;
    st.appearance.theme = gs::app::UiTheme::kLight;
    u->h.app->set_settings(st);
    u->A->command("nav.root");
    return true;
  });

  // 6. Size grouping (All / Bucket / Simple), Light + Dark.
  add("u15-size-grouping", [u] {
    if (u->loading() || u->A->browser().path() != "-") return false;
    if (u->A->browser().view().size_grouping != gs::app::SizeGrouping::kSimple) {
      const auto btn = u->probe(views_slot::kSizeGroup0 + 2);  // Simple
      if (btn.valid()) click(u->win(), btn.cx(), btn.cy());
      u->park_pointer();
      return false;
    }
    if (u->h.waited() < 2) return false;
    u->park_pointer();
    const bool simple_ok = u->A->browser().view().size_grouping == gs::app::SizeGrouping::kSimple &&
                           u->vb().get_size_grouping() == 2;
    u->h.shot(u->win(), "u15_grouped_light.png");
    u->set_theme(gs::app::UiTheme::kDark);
    u->h.record("u15-size-grouping", simple_ok,
                "Simple grouping active=" + std::to_string(simple_ok));
    return true;
  });
  add("u15-size-grouping-dark", [u] {
    if (u->h.waited() < 2) return false;
    u->park_pointer();
    u->h.shot(u->win(), "u15_grouped_dark.png");
    u->set_theme(gs::app::UiTheme::kLight);
    const auto bucket = u->probe(views_slot::kSizeGroup0 + 1);
    if (bucket.valid()) click(u->win(), bucket.cx(), bucket.cy());
    const bool bucket_ok = u->A->browser().view().size_grouping == gs::app::SizeGrouping::kBucket;
    const auto all = u->probe(views_slot::kSizeGroup0);
    if (all.valid()) click(u->win(), all.cx(), all.cy());
    u->park_pointer();
    const bool all_ok = u->A->browser().view().size_grouping == gs::app::SizeGrouping::kAll;
    u->h.record("u15-size-grouping-cycle", bucket_ok && all_ok,
                "Bucket=" + std::to_string(bucket_ok) + " All=" + std::to_string(all_ok));
    return true;
  });

  // 7. Copy Node Table + Grid Image PNG export.
  add("u15-exports", [u] {
    if (u->h.waited() == 0) {
      u->A->command("edit.copy_node_table");
      u->grid_png = u->h.docs.parent_path() / "u15_grid_export.png";
      std::error_code ec;
      fs::remove(u->grid_png, ec);
      auto sd = std::make_unique<ScriptedDialogs>();
      sd->answers.push_back(u->grid_png);
      u->saved_dialogs = u->h.app->set_dialogs(std::move(sd));
      u->A->command("file.export.image");
      return false;
    }
    if (u->h.waited() < 2) return false;
    if (u->saved_dialogs) u->h.app->set_dialogs(std::move(u->saved_dialogs));
    const std::string tsv = u->A->views().node_table_tsv();
    const bool tsv_ok = tsv.starts_with("hand\tcombos\tweight\t") && tsv.find("\tEV\tEq\tEQR\n") != std::string::npos;
    bool png_ok = false;
    uintmax_t png_bytes = 0;
    if (fs::exists(u->grid_png)) {
      png_bytes = fs::file_size(u->grid_png);
      std::ifstream in(u->grid_png, std::ios::binary);
      char hdr[8] = {};
      in.read(hdr, 8);
      static constexpr char kPng[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1a', '\n'};
      png_ok = png_bytes > 1000 && std::equal(std::begin(kPng), std::end(kPng), std::begin(hdr));
    }
    const auto geom = u->vb().get_geometry();
    u->h.record("u15-exports", tsv_ok && png_ok,
                "node_table_tsv=" + std::to_string(tsv.size()) + "B grid_png=" + std::to_string(png_bytes) +
                    "B col=" + std::to_string(int(geom.grid_col.width)) + "x" +
                    std::to_string(int(geom.grid_col.height)) + " grid=" + std::to_string(int(geom.grid.width)) +
                    "x" + std::to_string(int(geom.grid.height)));
    return true;
  });

  // 8. NodeCache + prefetch + Line memory (D8 & D15).
  add("u15-cache-and-line-memory", [u] {
    if (u->h.waited() == 0) {
      u->A->browser().go_to("X/B18/C/D8d/X");
      return false;
    }
    if (u->loading() || u->h.waited() < 2) return false;
    // Test NodeCache hit when stepping back to root (already cached).
    const uint64_t hits0 = u->A->browser().cache_hits();
    const uint64_t sent0 = u->A->browser().queries_sent();
    // Test Line memory (D15): rebranch box 0 to B18 on X/B18/C/D8d/X -> clean truncation to B18 with notice.
    const auto* s = u->A->browser().snapshot();
    int b18 = -1;
    if (s && !s->nav->line.empty()) {
      for (size_t i = 0; i < s->nav->line[0].actions.size(); ++i)
        if (s->nav->line[0].actions[i].token == "B18") b18 = int(i);
    }
    if (b18 >= 0) u->A->browser().rebranch(0, b18);
    u->hits_before = hits0;
    u->sent_before = sent0;
    return true;
  });
  add("u15-line-memory-check", [u] {
    if (u->loading() || u->h.waited() < 2) return false;
    const bool mem_ok = u->A->browser().path() == "B18" && u->A->browser().error().ok() &&
                        !u->A->browser().notice().empty();
    // Now go back to "-" which should hit NodeCache.
    const uint64_t hits0 = u->A->browser().cache_hits();
    const uint64_t sent0 = u->A->browser().queries_sent();
    u->A->command("nav.root");
    const bool cache_hit = u->A->browser().cache_hits() > hits0 && u->A->browser().queries_sent() == sent0;
    const bool prefetched = u->A->browser().prefetched_count() >= 1;
    u->h.record("u15-cache-and-line-memory", mem_ok && cache_hit && prefetched,
                "line_memory=" + std::to_string(mem_ok) + " cache_hit=" + std::to_string(cache_hit) +
                    " prefetched=" + std::to_string(u->A->browser().prefetched_count()));
    return true;
  });

  // 9. Settings v6 controls (Data presentation + Appearance, Light + Dark) and cleanup.
  add("u15-settings", [u] {
    if (u->h.waited() == 0) {
      u->h.app->show_settings(1);  // Data presentation tab
      return false;
    }
    if (u->h.waited() < 2) return false;
    auto* sw = u->h.app->settings_window();
    bool ok =
        sw && (*sw)->get_line_memory() && (*sw)->get_auto_refresh_values() && (*sw)->get_freq_index() == 0;
    if (sw) u->h.shot((*sw)->window(), "u15_settings_data_light.png");
    // Size buckets: shown in % of pot, an edit reaches data.bucket_edges, a bad one is refused.
    std::string buckets;
    if (sw) {
      buckets = std::string((*sw)->get_size_bucket_edges());
      const auto before = u->h.app->settings().data.bucket_edges;
      (*sw)->set_size_bucket_edges(slint::SharedString("30, 70, 120"));
      (*sw)->invoke_apply();
      const auto e = u->h.app->settings().data.bucket_edges;
      const bool edited = e.size() == 3 && std::abs(e[0] - 0.3) < 1e-9 && std::abs(e[2] - 1.2) < 1e-9;
      (*sw)->set_size_bucket_edges(slint::SharedString("30, 70"));
      (*sw)->invoke_apply();
      const bool refused = (*sw)->get_size_buckets_invalid() && u->h.app->settings().data.bucket_edges == e;
      (*sw)->set_size_bucket_edges(slint::SharedString(gs::app::edges_text({before[0] * 100, before[1] * 100, before[2] * 100})));
      (*sw)->invoke_apply();
      ok = ok && buckets == "40, 80, 125" && edited && refused && u->h.app->settings().data.bucket_edges == before;
    }
    u->set_theme(gs::app::UiTheme::kDark);
    u->h.record("u15-settings", ok,
                "Settings Data presentation shows Frequencies, Line memory, Auto-refresh; size buckets '" + buckets +
                    "' edit and refuse");
    return true;
  });
  add("u15-settings-data-dark", [u] {
    if (u->h.waited() < 2) return false;
    if (auto* sw = u->h.app->settings_window()) {
      u->h.shot((*sw)->window(), "u15_settings_data_dark.png");
    }
    u->set_theme(gs::app::UiTheme::kLight);
    u->h.app->show_settings(0);  // Appearance tab
    return true;
  });
  add("u15-settings-appearance", [u] {
    if (u->h.waited() < 2) return false;
    auto* sw = u->h.app->settings_window();
    const bool ok = sw && (*sw)->get_fill_index() == 0 && !(*sw)->get_normalize_weights();
    if (sw) u->h.shot((*sw)->window(), "u15_settings_appearance_light.png");
    u->set_theme(gs::app::UiTheme::kDark);
    u->h.app->show_settings(0);
    u->h.record("u15-settings-appearance", ok, "Settings Appearance shows Cell fill and Normalize squares");
    return true;
  });
  add("u15-settings-dark-and-restore", [u] {
    if (u->h.waited() < 2) return false;
    if (auto* sw = u->h.app->settings_window()) {
      u->h.shot((*sw)->window(), "u15_settings_appearance_dark.png");
      (*sw)->hide();
    }
    u->h.app->set_settings(u->saved_settings);
    return true;
  });
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(1600, "u15", add_u15_steps);

}  // namespace isolver
