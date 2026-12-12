// MC20b: the gate's checks of the preflop setup tab's sizes (iSolver --gate; docs/design/mc20b.md §4). A new
// window from the default preflop preset shows the Opens / 3-bets / 4-bets groups with the preset's sizes,
// one open field per non-blind position and the "Third player" choice (tree.capped_raises "rules"). A list of
// sizes, a position's open and an invalid squeeze go through the fields (one undo step each; the invalid
// draft blocks Build), the third-player choice writes and removes tree.capped_raises, and Undo takes every
// edit back to the preset.
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

#include "app.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "document.hpp"
#include "gate_steps.hpp"
#include "preflop_tab.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace {

using gs::app::PreflopTabModel;
using nlohmann::json;

json spot_of(const std::string& text) {
  json j = json::parse(text, nullptr, false);
  if (j.is_object() && j.contains("spot")) return j["spot"];
  return j;
}

struct MC20b {
  GateHooks h;
  Document* P = nullptr;
  bool ok = true;
  std::string why;

  bool alive() const {
    if (!P) return false;
    for (auto* d : h.app->documents())
      if (d == P && !d->closing() && d->workspace()) return true;
    return false;
  }
  bool lost(const std::string& step) {
    if (alive()) return false;
    h.record(step, false,
             P ? "the preflop window closed before this step" : "no preflop window (see mc20b-open)");
    return true;
  }
  const TreeState& ts() { return P->window()->global<TreeState>(); }
  const PreflopState& ps() { return P->window()->global<PreflopState>(); }
  gs::app::PreflopTabModel& model() { return P->preflop_tab()->model(); }
  json spot() { return spot_of(P->workspace()->document().doc().spot_json); }
  std::string field(int i) {
    const auto m = ts().get_fields();
    const auto r = m ? m->row_data(size_t(i)) : std::nullopt;
    return r ? std::string(r->text) : std::string("?");
  }
  void set_field(int i, const std::string& t) {
    ts().invoke_field_edited(i, slint::SharedString(t));
    ts().invoke_field_done(i);
  }
  std::string undo_title() { return P->menus().title("edit.undo"); }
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
  std::string verdict(const std::string& detail) {
    return ok ? detail : "wrong: " + why + " (" + detail + ")";
  }
};

void add_mc20b_steps(const GateHooks& hooks) {
  auto u = std::make_shared<MC20b>();
  u->h = hooks;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };

  add("mc20b-open", [u] {
    u->P = u->h.app->new_preflop("6max_100bb");
    if (!u->P) {
      u->h.record("mc20b-open", false, "File ▸ New from Template ▸ Preflop: 6-max 100bb opened no window");
      return true;
    }
    u->P->window()->window().set_size(slint::LogicalSize({1280.0f, 1000.0f}));
    return true;
  });
  // The preset's sizes in the three groups, the per-position opens and the third-player choice.
  add("mc20b-sizes", [u] {
    if (u->lost("mc20b-sizes")) return true;
    if (u->h.waited() < 3) return false;
    u->start();
    u->need(u->P->preflop_tab() != nullptr, "the preflop tab");
    if (!u->P->preflop_tab()) {
      u->h.record("mc20b-sizes", false, "no preflop tab");
      return true;
    }
    u->need(u->field(PreflopTabModel::kOpen) == "2.5bb" && u->field(PreflopTabModel::kSbOpen) == "3bb",
            "opens 2.5bb, SB 3bb");
    u->need(
        u->field(PreflopTabModel::kThreebetIp) == "3x" && u->field(PreflopTabModel::kThreebetSb) == "4x" &&
            u->field(PreflopTabModel::kThreebetBb) == "5x" &&
            u->field(PreflopTabModel::kSqueeze) == "4.5x+2.5bb/caller",
        "3-bets 3x / 4x / 5x, squeeze 4.5x+2.5bb/caller (" + u->field(PreflopTabModel::kThreebetBb) + ")");
    u->need(u->field(PreflopTabModel::kFourbetIp) == "2.2x" &&
                u->field(PreflopTabModel::kFourbetOop) == "2.5x" &&
                u->field(PreflopTabModel::kColdFourbet) == "2.4x",
            "4-bets 2.2x / 2.5x / cold 2.4x");
    const auto pos = u->ps().get_open_positions();
    u->need(pos && pos->row_count() == 4 && pos->row_data(0) == slint::SharedString("UTG") &&
                pos->row_data(3) == slint::SharedString("BTN"),
            "four per-position opens, UTG .. BTN");
    u->need(u->ps().get_open_default() == "2.5bb" && u->field(PreflopTabModel::kOpenAt0).empty(),
            "the position fields empty, their placeholder the open");
    u->need(u->ps().get_capped() == 1 && u->ps().get_capped_enabled(), "third-player raises with sizes");
    u->need(u->spot()["tree"]["capped_raises"] == "rules", "the spot writes capped_raises \"rules\"");
    const auto rules = u->ps().get_rule_lines();
    u->need(rules && rules->row_count() == 11, "eleven rule lines");
    u->h.grab(u->P->window()->window(), 990);
    u->need(tree_probe_rect(u->ts(), pf_slot::kCappedRaises).x >= 0, "the Third player choice on screen");
    u->h.record(
        "mc20b-sizes", u->ok,
        u->verdict("3-bets " + u->field(PreflopTabModel::kThreebetIp) + " / " +
                   u->field(PreflopTabModel::kThreebetSb) + " / " + u->field(PreflopTabModel::kThreebetBb) +
                   ", squeeze " + u->field(PreflopTabModel::kSqueeze) + ", 4-bets " +
                   u->field(PreflopTabModel::kFourbetIp) + " / " + u->field(PreflopTabModel::kFourbetOop) +
                   " / cold " + u->field(PreflopTabModel::kColdFourbet)));
    u->h.shot(u->P->window()->window(), "mc20b_sizes.png");
    return true;
  });
  // A list, a position's open, an invalid squeeze (blocks Build), each one undo step; Undo back to the
  // preset.
  add("mc20b-edit", [u] {
    if (u->lost("mc20b-edit")) return true;
    u->start();
    u->set_field(PreflopTabModel::kThreebetBb, "4x,5.5x");
    const json r1 = u->spot()["tree"]["preflop"];
    u->need(u->field(PreflopTabModel::kThreebetBb) == "4x, 5.5x" && r1.size() == 11 &&
                r1[5]["raise"] == json({"4x", "5.5x"}),
            "BB 3-bet 4x, 5.5x in its rule (" + u->field(PreflopTabModel::kThreebetBb) + ")");
    u->need(u->undo_title() == "Undo Edit BB 3-bet", "one undo step (" + u->undo_title() + ")");
    u->set_field(PreflopTabModel::kOpenAt0 + 3, "2.2bb");  // BTN
    const json r2 = u->spot()["tree"]["preflop"];
    u->need(
        r2.size() == 12 && r2[1]["when"]["position"] == json({"BTN"}) && r2[1]["raise"] == json({"2.2bb"}),
        "BTN open 2.2bb before the general open");
    u->need(u->undo_title() == "Undo Edit BTN open", "one undo step (" + u->undo_title() + ")");
    u->set_field(PreflopTabModel::kSqueeze, "4x+1bb");
    u->need(!u->P->window()->get_can_build() &&
                std::string(u->ts().get_blocked_text()).starts_with("Fix: Squeeze"),
            "an invalid squeeze blocks Build ('" + std::string(u->ts().get_blocked_text()) + "')");
    u->h.shot(u->P->window()->window(), "mc20b_edited.png");
    u->set_field(PreflopTabModel::kSqueeze, "4.5x+2.5bb/caller");
    u->need(u->P->window()->get_can_build(), "fixed: Build allowed");
    u->P->command("edit.undo");
    u->P->command("edit.undo");
    u->need(u->ps().get_preset_selected() == 0 && u->field(PreflopTabModel::kThreebetBb) == "5x" &&
                u->field(PreflopTabModel::kOpenAt0 + 3).empty(),
            "Undo twice: the preset again");
    u->h.record("mc20b-edit", u->ok, u->verdict("BB 3-bet list, BTN open, invalid squeeze, Undo"));
    return true;
  });
  // The third-player choice: all-in only removes tree.capped_raises; with sizes writes it again (Undo).
  add("mc20b-capped", [u] {
    if (u->lost("mc20b-capped")) return true;
    u->start();
    u->ts().invoke_choice_set("pf.capped_raises", 0);
    u->need(!u->spot()["tree"].contains("capped_raises") && u->ps().get_capped() == 0,
            "all-in only: no tree.capped_raises");
    u->need(std::string(u->ps().get_cap_line()).find("all-in only") != std::string::npos,
            "the cap line says so");
    u->need(u->undo_title() == "Undo Third-Player Raises All-In Only",
            "one undo step (" + u->undo_title() + ")");
    u->P->command("edit.undo");
    u->need(u->spot()["tree"]["capped_raises"] == "rules" && u->ps().get_capped() == 1,
            "Undo: with sizes again");
    u->ts().invoke_choice_set("pf.profile", 1);  // push / fold: no sized raises, the choice is hidden
    u->need(!u->spot()["tree"].contains("capped_raises") && !u->ps().get_capped_enabled(),
            "push / fold: none");
    u->P->command("edit.undo");
    u->need(u->ps().get_preset_selected() == 0, "Undo: the preset");
    u->h.record("mc20b-capped", u->ok, u->verdict("Third player: all-in only <-> with sizes; push / fold"));
    u->P->close_now();
    u->P = nullptr;
    return true;
  });
}

}  // namespace

const GateStepRegistration kGateSteps(2400, "mc20b", add_mc20b_steps);

}  // namespace isolver
