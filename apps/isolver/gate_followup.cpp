// A step set of the S1 shell gate (gate_core.hpp), registered in key order (gate_steps.hpp).
#include "gate_core.hpp"

namespace isolver::gate_core {

// Browser follow-up: the reference product's 3.8 deltas (gate_followup.cpp).
void Gate::steps_followup() {
  // ---- Browser follow-up (docs/design/ui_browser_followup.md): the reference product's 3.8 deltas ----------
  // At the root in Strategy and chips: the bet's size in % of the pot on its line chip and its action box; the
  // pointer on a box shows the box's hover line in the mix bar's place; a click selects the box and draws a
  // ring outside it in Accent.selection (pixel-checked in both themes, the unselected box has none); the
  // data buttons' short labels with the long names in the tooltips, Blockers disabled.
  add("fu-start", [this] {
    if (A->browser().loading() || waited < 1) return false;
    A->command("view.data:strategy");
    A->command("view.units.chips");
    return true;
  });
  add("fu-bet-size", [this] {
    const auto* s = A->browser().snapshot();
    if (A->browser().loading() || !s || A->browser().path() != "-" || waited < 2) return false;
    const auto& acts = s->node().header.actions;
    const auto boxes = vb().get_actions();
    const auto line = A->window()->get_line_boxes();
    std::vector<std::string> chips;
    for (size_t b = 0; b < line->row_count(); ++b) {
      const auto box = line->row_data(b);
      if (!box || !box->current) continue;
      for (size_t e = 0; e < box->entries->row_count(); ++e)
        chips.push_back(std::string(box->entries->row_data(e)->label));
    }
    int sized = 0, on_box = 0, on_chip = 0;
    std::string seen;
    for (const auto& a : acts) {
      const std::string pct = gs::app::pot_share_text(a);
      if (pct.empty()) continue;
      ++sized;
      const std::string want = "(" + pct + ")";
      for (size_t i = 0; i < boxes->row_count(); ++i)
        if (const std::string l(boxes->row_data(i)->label); l.find(want) != std::string::npos) {
          ++on_box;
          seen += (seen.empty() ? "box '" : "', box '") + l;
        }
      for (const auto& c : chips)
        if (c.find(want) != std::string::npos) {
          ++on_chip;
          seen += "', chip '" + c;
        }
    }
    record("fu-bet-size", sized > 0 && on_box == sized && on_chip == sized,
           std::to_string(sized) + " sized actions at the root, " + std::to_string(on_box) + " boxes and " +
               std::to_string(on_chip) + " line chips carry the size in % of the pot (" + seen + "')");
    const auto b = probe(views_slot::kBox0);
    events.clear();
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{b.cx(), b.cy()}));
    return true;
  });
  add("fu-box-hover", [this] {
    if (waited < 2) return false;
    const auto& v = vb();
    const auto a = v.get_actions()->row_data(0);
    const std::string hover = a ? std::string(a->hover_text) : "";
    fu_ok = a && v.get_hovered_box() == 0 && hover.starts_with(std::string(a->label)) &&
            hover.find(" combos (") != std::string::npos && hover.find("real ") != std::string::npos;
    fu_detail =
        "pointer on box 0 -> hovered box " + std::to_string(v.get_hovered_box()) + ", line '" + hover + "'";
    shot(win(A), "fu_box_hover_light.png");
    fu_theme_before = app.settings().appearance.theme;
    auto st = app.settings();
    st.appearance.theme = gs::app::UiTheme::kDark;
    app.set_settings(st);
    return true;
  });
  add("fu-box-hover-dark", [this] {
    if (waited < 2) return false;
    shot(win(A), "fu_box_hover_dark.png");
    // A node change removes the hovered box without an exit event: the turn's deal has no boxes.
    A->browser().go_to(fu_chance_path);
    return true;
  });
  add("fu-box-hover-chance", [this] {
    if (A->browser().loading() || A->browser().path() != fu_chance_path || waited < 2) return false;
    fu_node_ok = vb().get_hovered_box() == -1;
    fu_node_detail = "pointer on box 0, then " + fu_chance_path + " (" +
                     std::to_string(vb().get_actions()->row_count()) + " boxes) -> hovered box " +
                     std::to_string(vb().get_hovered_box());
    // The pointer moves off the summary, then back to the root: its boxes come back, the hover must not.
    const auto n = probe(views_slot::kNodeInfo);
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{n.cx(), n.cy()}));
    A->browser().go_to("-");
    return true;
  });
  add("fu-box-hover-back", [this] {
    if (A->browser().loading() || A->browser().path() != "-" || waited < 2) return false;
    const int h = vb().get_hovered_box();
    record("fu-box-hover-node", fu_node_ok && h == -1 && vb().get_actions()->row_count() > 0,
           fu_node_detail + "; pointer elsewhere, back to the root -> hovered box " + std::to_string(h) +
               " (no stale hover line)");
    win(A).dispatch_pointer_exit_event();
    return true;
  });
  add("fu-box-hover-left", [this] {
    if (waited < 2) return false;
    record("fu-box-hover", fu_ok && vb().get_hovered_box() == -1,
           fu_detail + "; pointer gone -> hovered box " + std::to_string(vb().get_hovered_box()) +
               " (the bar again)");
    const auto b = probe(views_slot::kBox0);
    events.clear();
    click(win(A), b.cx(), b.cy());
    return true;
  });
  add("fu-box-select-dark", [this] {
    if (waited < 2) return false;
    const auto b0 = probe(views_slot::kBox0), b1 = probe(views_slot::kBox0 + 1);
    const slint::Color want = vb().get_selection_color();
    const auto st = vb().get_chip_states();
    const bool selected = st->row_count() >= 2 && *st->row_data(0) == 1 && *st->row_data(1) != 1;
    // The ring is a hairline outside the box and two px wide: its middle is two px left of the box.
    const auto [on, on_ok] = pixel_at(b0.x - 2, b0.cy(), want, 24);
    const auto [off, off_ok] = pixel_at(b1.x - 2, b1.cy(), want, 24);
    fu_ok = selected && on_ok && !off_ok && b1.valid();
    fu_detail = std::string("click box 0 -> selected ") + (selected ? "yes" : "NO") + "; dark: ring " + on +
                (on_ok ? "" : " (WRONG)") + ", box 1's edge " + off + (off_ok ? " (WRONG: ring)" : "");
    shot(win(A), "fu_box_selected_dark.png");
    auto s = app.settings();
    s.appearance.theme = gs::app::UiTheme::kLight;
    app.set_settings(s);
    return true;
  });
  add("fu-box-select", [this] {
    if (waited < 2) return false;
    const auto b0 = probe(views_slot::kBox0), b1 = probe(views_slot::kBox0 + 1);
    const slint::Color want = vb().get_selection_color();
    const auto [on, on_ok] = pixel_at(b0.x - 2, b0.cy(), want, 24);
    const auto [off, off_ok] = pixel_at(b1.x - 2, b1.cy(), want, 24);
    shot(win(A), "fu_box_selected_light.png");
    record("fu-box-select", fu_ok && on_ok && !off_ok,
           fu_detail + "; light: ring " + on + (on_ok ? "" : " (WRONG)") + ", box 1's edge " + off +
               (off_ok ? " (WRONG: ring)" : ""));
    auto s = app.settings();
    s.appearance.theme = fu_theme_before;
    app.set_settings(s);
    A->window()->global<ViewsBridge>().invoke_filter_cleared();
    win(A).dispatch_pointer_exit_event();
    return true;
  });
  add("fu-data-buttons", [this] {
    if (waited < 2) return false;
    const auto& v = vb();
    const auto st = v.get_chip_states();
    bool cleared = true;
    for (size_t i = 0; i < st->row_count(); ++i) cleared = cleared && *st->row_data(i) != 1;
    const auto top = v.get_data_strategy();
    const bool top_ok = top->row_count() == 4 && std::string(top->row_data(0)->title) == "Strategy" &&
                        std::string(top->row_data(1)->title) == "Strategy+EV" &&
                        std::string(top->row_data(2)->title) == "S+R" &&
                        std::string(top->row_data(3)->title) == "Compare";
    bool seats = v.get_data_seats()->row_count() > 0;
    std::string labels;
    for (size_t r = 0; seats && r < v.get_data_seats()->row_count(); ++r) {
      const auto b = v.get_data_seats()->row_data(r)->buttons;
      seats = b->row_count() == 3 && std::string(b->row_data(0)->title) == "Range" &&
              std::string(b->row_data(1)->title) == "Eq" &&
              std::string(b->row_data(1)->tip).starts_with("Equity of ") &&
              std::string(b->row_data(2)->title) == "EV";
      if (r == 0)
        for (size_t k = 0; k < b->row_count(); ++k) labels += (k ? " " : "") + std::string(b->row_data(k)->title);
    }
    record("fu-data-buttons", top_ok && seats && cleared,
           "strategy row has Strategy / Strategy+EV (S+R, Compare hidden), seat rows '" + labels +
               "' (Eq tooltip 'Equity of …', Blockers hidden); box selection " +
               (cleared ? "cleared" : "NOT cleared"));
    return true;
  });
}
const GateStepRegistration kGateSteps_followup(500, "followup", [](const GateHooks& h) { h.gate->steps_followup(); });

}  // namespace isolver::gate_core
