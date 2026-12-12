// MC21b: the gate's checks of the Preflop Tree Editor (iSolver --gate; docs/design/mc21.md §8, §9). A new window
// from the default preflop preset: the setup tab's Tree edits row says "No edits"; Tree ▸ Tree Editor… opens the
// editor at the root; a node edit (the BB's 11bb 3-bet vs the BTN), a pattern edit (every similar spot), the
// capped seat's squeeze size, Apply as one undo step "Edit Preflop Tree", the row and the field mark. A field
// change that strands an edit asks (Re-anchor / Remove them); a stale edit in the editor shows Re-anchor ▾. Then
// Build / Go and the browser's Edit this spot… opens the editor at the browser's node. Light and dark shots.
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

#include "app.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/preflop_tree_editor.hpp"
#include "document.hpp"
#include "gate_steps.hpp"
#include "preflop_tab.hpp"
#include "preflop_tree_editor_controller.hpp"

namespace isolver {

namespace {

using gs::app::PreflopTabModel;
using nlohmann::json;

json spot_of(const std::string& text) {
  json j = json::parse(text, nullptr, false);
  if (j.is_object() && j.contains("spot")) return j["spot"];
  return j;
}

struct MC21b {
  GateHooks h;
  Document* P = nullptr;
  bool ok = true;
  std::string why;
  std::vector<std::string> steps;  // the line still to click (chip tokens)

  bool alive() const {
    if (!P) return false;
    for (auto* d : h.app->documents())
      if (d == P && !d->closing() && d->workspace()) return true;
    return false;
  }
  bool lost(const std::string& step) {
    if (alive() && P->preflop_tree_editor()) return false;
    h.record(step, false, P ? "the preflop window closed before this step" : "no preflop window (see mc21b-open)");
    return true;
  }
  PreflopTreeEditorController& ed() { return *P->preflop_tree_editor(); }
  gs::app::PreflopTreeEditorModel& m() { return ed().model(); }
  PreflopTreeEditorWindow* win() { return ed().window() ? &**ed().window() : nullptr; }
  const TreeState& ts() { return P->window()->global<TreeState>(); }
  const PreflopState& ps() { return P->window()->global<PreflopState>(); }
  json spot() { return spot_of(P->workspace()->document().doc().spot_json); }
  json edits() {
    const json s = spot();
    return s.contains("tree") && s["tree"].contains("edits") ? s["tree"]["edits"] : json::array();
  }
  std::string undo_title() { return P->menus().title("edit.undo"); }
  void set_field(int i, const std::string& t) {
    ts().invoke_field_edited(i, slint::SharedString(t));
    ts().invoke_field_done(i);
  }
  std::string mark(int i) {
    const auto f = ts().get_fields();
    const auto r = f ? f->row_data(size_t(i)) : std::nullopt;
    return r ? std::string(r->mark) : std::string("?");
  }
  void theme(bool dark) {
    const ThemeId id = dark ? ThemeId::Dark : ThemeId::Light;
    P->window()->global<ThemeState>().set_id(id);
    if (auto* w = win()) w->global<ThemeState>().set_id(id);
  }
  int row(const std::string& token) {
    for (size_t i = 0; i < m().rows().size(); ++i)
      if (m().rows()[i].token == token) return int(i);
    return -1;
  }
  // Clicks the line's chips one by one (each waits for the editor's answer); true once at the end.
  bool walk() {
    if (!m().idle()) return false;
    if (steps.empty()) return true;
    const int r = row(steps.front());
    if (r < 0) {
      need(false, "no chip " + steps.front() + " at " + m().path());
      steps.clear();
      return true;
    }
    win()->invoke_chip_clicked(r);
    steps.erase(steps.begin());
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
  std::string verdict(const std::string& detail) { return ok ? detail : "wrong: " + why + " (" + detail + ")"; }
};

void add_mc21b_steps(const GateHooks& hooks) {
  auto u = std::make_shared<MC21b>();
  u->h = hooks;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };

  add("mc21b-open", [u] {
    u->P = u->h.app->new_preflop("6max_100bb");
    if (!u->P) {
      u->h.record("mc21b-open", false, "File ▸ New from Template ▸ Preflop: 6-max 100bb opened no window");
      return true;
    }
    u->P->window()->window().set_size(slint::LogicalSize({1280.0f, 1000.0f}));
    return true;
  });
  // The setup tab's row, then Tree ▸ Tree Editor… (enabled in a preflop document) at the root.
  add("mc21b-entry", [u] {
    if (u->lost("mc21b-entry")) return true;
    if (u->h.waited() < 3) return false;
    u->start();
    u->need(std::string(u->ps().get_tree_edits_text()) == "No edits", "the Tree edits row says No edits");
    u->need(u->P->menus().enabled("tree.editor"), "Tree ▸ Tree Editor… enabled");
    u->h.shot(u->P->window()->window(), "mc21b_setup_no_edits.png");
    u->P->command("tree.editor");
    u->need(u->ed().visible() && u->win(), "the editor window open");
    u->h.record("mc21b-entry", u->ok, u->verdict("setup row 'No edits'; Tree ▸ Tree Editor… opened the editor"));
    return true;
  });
  add("mc21b-root", [u] {
    if (u->lost("mc21b-root") || !u->win()) return true;
    if (!u->m().idle() || u->h.waited() < 3) return false;
    u->start();
    u->need(u->m().path() == "-" && u->row("F") >= 0 && u->row("R250") >= 0, "UTG's fold and 2.5bb open");
    u->need(u->m().seats().size() == 6, "six seats in the strip");
    u->need(std::string(u->win()->get_node_title()).starts_with("UTG first in"),
            "the node title ('" + std::string(u->win()->get_node_title()) + "')");
    u->need(u->m().rows()[size_t(std::max(0, u->row("R250")))].source.starts_with("Rule "), "provenance in words");
    u->h.record("mc21b-root", u->ok, u->verdict(std::string(u->win()->get_stats_text())));
    u->steps = {"F", "F", "F", "R250", "F"};
    return true;
  });
  // Walk to the BB facing the BTN's open; Add size 11bb at this spot (with its preview).
  add("mc21b-node-edit", [u] {
    if (u->lost("mc21b-node-edit") || !u->win()) return true;
    if (!u->walk()) return false;
    u->start();
    u->need(u->m().selector() == "UTG:F/HJ:F/CO:F/BTN:R/SB:F", "at the BB vs the BTN (" + u->m().selector() + ")");
    u->win()->set_add_size_text("11bb");
    u->win()->invoke_size_edited("11bb");
    u->win()->invoke_add_size("11bb");
    return true;
  });
  add("mc21b-node-edited", [u] {
    if (u->lost("mc21b-node-edited") || !u->win()) return true;
    if (!u->m().idle() || u->h.waited() < 2) return false;
    const int r = u->row("R1100");
    u->need(r >= 0 && u->m().rows()[size_t(r)].edited && u->m().rows()[size_t(r)].source.starts_with("Edit #1"),
            "the 11bb row, edited, 'Edit #1 · this spot'");
    u->need(u->m().edits().size() == 1 && u->win()->get_can_apply() && u->win()->get_total_count() == 1,
            "one staged edit, Apply enabled");
    u->need(std::string(u->win()->get_stats_text()).find(" → ") != std::string::npos, "the header's delta");
    u->h.record("mc21b-node-edit", u->ok,
                u->verdict("Add size 11bb at " + u->m().selector() + ": " + std::string(u->win()->get_stats_text())));
    u->theme(false);
    return true;
  });
  add("mc21b-shot-node-light", [u] {
    if (u->lost("mc21b-shot-node-light") || !u->win()) return true;
    if (u->h.waited() < 2) return false;
    u->h.shot(u->win()->window(), "mc21b_editor_node_light.png");
    u->theme(true);
    return true;
  });
  add("mc21b-shot-node-dark", [u] {
    if (u->lost("mc21b-shot-node-dark") || !u->win()) return true;
    if (u->h.waited() < 2) return false;
    u->h.shot(u->win()->window(), "mc21b_editor_node_dark.png");
    u->theme(false);
    // Every similar spot: the scope's terms and the match count, then a 13bb 3-bet there.
    u->win()->invoke_scope_changed(2);
    return true;
  });
  add("mc21b-pattern", [u] {
    if (u->lost("mc21b-pattern") || !u->win()) return true;
    if (!u->m().idle() || u->h.waited() < 2) return false;
    u->start();
    const std::string scope(u->win()->get_scope_text());
    u->need(scope.ends_with("matches 1 decision") && u->win()->get_terms()->row_count() == 4,
            "four terms, one decision ('" + scope + "')");
    u->win()->invoke_add_size("13bb");
    return true;
  });
  add("mc21b-pattern-edited", [u] {
    if (u->lost("mc21b-pattern-edited") || !u->win()) return true;
    if (!u->m().idle() || u->h.waited() < 2) return false;
    const json e0 = json::parse(u->m().edits().front(), nullptr, false);
    u->need(u->m().edits().size() == 2 && e0.contains("when") && !e0.contains("at"), "the pattern first");
    u->need(u->row("R1300") >= 0 && u->win()->get_pattern_count() == 1, "the 13bb row, one pattern");
    u->h.record("mc21b-pattern", u->ok, u->verdict(std::string(u->win()->get_scope_text())));
    u->h.shot(u->win()->window(), "mc21b_editor_pattern_light.png");
    // The capped seat: BTN opens, SB calls; the BB gets a squeeze size by edit (decision 4).
    u->win()->invoke_scope_changed(0);
    u->m().root();
    u->steps = {"F", "F", "F", "R250", "C"};
    return true;
  });
  add("mc21b-squeeze", [u] {
    if (u->lost("mc21b-squeeze") || !u->win()) return true;
    if (!u->walk()) return false;
    if (u->h.waited() < 1) return false;
    u->start();
    u->need(u->m().node_capped(), "the BB facing an open and a caller is capped");
    bool cap_row = false;
    for (const auto& r : u->m().rows()) cap_row = cap_row || (r.disabled_row && r.label == "Call");
    u->need(cap_row, "the cap's Call row, disabled with its reason");
    u->win()->invoke_add_size("15bb");
    return true;
  });
  add("mc21b-squeeze-edited", [u] {
    if (u->lost("mc21b-squeeze-edited") || !u->win()) return true;
    if (!u->m().idle() || u->h.waited() < 2) return false;
    u->need(u->row("R1500") >= 0 && u->m().edits().size() == 3 && u->m().error_text().empty(),
            "a 15bb squeeze at the capped seat");
    u->h.record("mc21b-squeeze", u->ok, u->verdict("capped BB: squeeze 15bb by edit, " +
                                                   std::to_string(u->m().edits().size()) + " staged edits"));
    u->h.shot(u->win()->window(), "mc21b_editor_capped_light.png");
    // In-window undo / redo, then Apply.
    u->win()->invoke_undo();
    return true;
  });
  add("mc21b-apply", [u] {
    if (u->lost("mc21b-apply") || !u->win()) return true;
    if (!u->m().idle()) return false;
    u->start();
    u->need(u->m().edits().size() == 2 && u->win()->get_can_redo(), "Undo in the window: two edits, Redo enabled");
    u->win()->invoke_redo();
    u->need(u->m().edits().size() == 3, "Redo: three");
    return true;
  });
  add("mc21b-apply-commit", [u] {
    if (u->lost("mc21b-apply") || !u->win()) return true;
    if (!u->m().idle()) return false;
    const size_t before = u->P->workspace()->document().undo_stack().size();
    u->ed().commit();
    if (!u->ed().visible()) {
      u->need(u->P->workspace()->document().undo_stack().size() == before + 1 &&
                  u->undo_title() == "Undo Edit Preflop Tree",
              "one undo step 'Edit Preflop Tree' (" + u->undo_title() + ")");
      const json e = u->edits();
      u->need(e.size() == 3 && e[0].contains("when") && e[1].contains("hint") && e[2].contains("hint"),
              "written in the normal order with hints");
      u->need(std::string(u->ps().get_tree_edits_text()) == "2 spots, 1 pattern edited",
              "the row ('" + std::string(u->ps().get_tree_edits_text()) + "')");
      u->need(u->mark(PreflopTabModel::kThreebetBb) == "edited at 1 spot" &&
                  u->mark(PreflopTabModel::kSqueeze) == "edited at 1 spot",
              "the BB 3-bet and squeeze marks ('" + u->mark(PreflopTabModel::kThreebetBb) + "', '" +
                  u->mark(PreflopTabModel::kSqueeze) + "')");
    } else {
      u->need(false, "Apply left the window open (" + u->m().error_text() + ")");
    }
    u->h.record("mc21b-apply", u->ok, u->verdict("Apply: " + std::string(u->ps().get_tree_edits_text())));
    u->h.shot(u->P->window()->window(), "mc21b_setup_edited_light.png");
    // The BTN opens 2bb and 2.5bb: the BB's node edit loses its spot; the tab asks.
    u->h.clear_events();
    u->set_field(PreflopTabModel::kOpenAt0 + 3, "2bb, 2.5bb");
    return true;
  });
  add("mc21b-stale-prompt", [u] {
    if (u->lost("mc21b-stale-prompt")) return true;
    if (u->h.waited() < 2) return false;
    u->start();
    if (!u->h.saw("pf-prompt:Tree Edits Lose Their Spot") || !u->h.app->confirm_dialog()) {
      u->h.record("mc21b-stale-prompt", false, "no prompt after the BTN open change (row '" +
                                                   std::string(u->ps().get_tree_edits_text()) + "')");
      return true;
    }
    const auto& d = **u->h.app->confirm_dialog();
    const std::string msg(d.get_message());
    u->need(msg.find("without their spot") != std::string::npos || msg.find("without its spot") != std::string::npos,
            "the prompt ('" + msg + "')");
    u->h.shot(d.window(), "mc21b_stale_prompt_light.png");
    u->h.app->answer_confirm(DialogChoice::kAccept);  // Re-anchor
    const json e = u->edits();
    bool moved = false;
    for (const json& x : e) moved = moved || x.value("at", "") == "UTG:F/HJ:F/CO:F/BTN:R2of2/SB:F";
    u->need(moved && u->undo_title() == "Undo Edit BTN open", "re-anchored in the field's undo step");
    u->P->command("edit.undo");
    u->set_field(PreflopTabModel::kOpenAt0 + 3, "2bb, 2.5bb");
    u->h.app->answer_confirm(DialogChoice::kDestructive);  // Remove them
    // Both node edits name BTN:R (the BB's 3-bet and the capped BB's squeeze): the pattern stays.
    u->need(u->edits().size() == 1, "Remove them: both node edits gone (" + std::to_string(u->edits().size()) + ")");
    u->h.record("mc21b-stale-prompt", u->ok, u->verdict("BTN open 2bb, 2.5bb: Re-anchor, Undo, Remove them"));
    // A stale edit in the editor (left by Undo over a hand-edited list): Re-anchor ▾ there.
    u->P->command("edit.undo");
    const std::string sj = u->P->workspace()->document().doc().spot_json;
    gs::app::PreflopSetup s = *gs::app::preflop_setup_from_spot(sj);
    s.sizes.open_at["BTN"] = "2bb, 2.5bb";
    const auto stale = gs::app::patch_preflop_spot(sj, s);
    if (stale) u->P->workspace()->document().update("Gate: Stale Edit", [&](gs::app::SpotDocument& doc) { doc.spot_json = *stale; });
    u->P->preflop_tab()->refresh();
    u->P->command("tree.editor");
    return true;
  });
  add("mc21b-stale-editor", [u] {
    if (u->lost("mc21b-stale-editor") || !u->win()) return true;
    if (!u->m().idle() || u->h.waited() < 2) return false;
    u->start();
    u->need(std::string(u->ps().get_tree_edits_text()) == "2 edits no longer match" && u->ps().get_tree_edits_error(),
            "the row in red ('" + std::string(u->ps().get_tree_edits_text()) + "')");
    u->need(u->m().stale_count() == 2 && u->win()->get_stale_count() == 2 && !u->win()->get_can_apply(),
            "two stale edits, Apply blocked");
    u->theme(false);
    return true;
  });
  add("mc21b-shot-stale-light", [u] {
    if (u->lost("mc21b-shot-stale-light") || !u->win()) return true;
    if (u->h.waited() < 2) return false;
    u->h.shot(u->win()->window(), "mc21b_editor_stale_light.png");
    u->theme(true);
    return true;
  });
  add("mc21b-shot-stale-dark", [u] {
    if (u->lost("mc21b-shot-stale-dark") || !u->win()) return true;
    if (u->h.waited() < 2) return false;
    u->h.shot(u->win()->window(), "mc21b_editor_stale_dark.png");
    u->theme(false);
    return true;
  });
  // Re-anchor ▾ one stale edit at a time (each answer re-lists them), then Apply.
  add("mc21b-reanchor", [u] {
    if (u->lost("mc21b-reanchor") || !u->win()) return true;
    if (!u->m().idle() || u->h.waited() < 2) return false;
    for (const auto& e : u->m().edit_rows())
      if (e.stale && u->h.waited() < 40) {
        u->win()->invoke_reanchor(e.index, e.preselect >= 0 ? e.preselect : 0);
        return false;
      }
    u->need(u->m().stale_count() == 0 && u->win()->get_can_apply(), "re-anchored: Apply enabled");
    u->ed().commit();
    u->need(!u->ed().visible() && std::string(u->ps().get_tree_edits_text()) == "2 spots, 1 pattern edited",
            "applied ('" + std::string(u->ps().get_tree_edits_text()) + "')");
    u->h.record("mc21b-reanchor", u->ok, u->verdict("Re-anchor ▾ in the editor, Apply"));
    // Undo twice: the stale document, then the gate's change.
    u->P->command("edit.undo");
    u->P->command("edit.undo");
    u->P->command("tree.build");
    return true;
  });
  // Build, Go (the stub engine), the browser at the BB vs the BTN; Edit this spot… opens the editor there.
  add("mc21b-solve", [u] {
    if (u->lost("mc21b-solve")) return true;
    const auto st = u->P->workspace()->job().state();
    if ((st == gs::api::JobState::kEmpty && u->h.waited() >= 40) || st == gs::api::JobState::kFailed) {
      u->h.record("mc21b-solve", false, "Build failed or ran nothing (blocked '" + std::string(u->ts().get_blocked_text()) +
                                            "', row '" + std::string(u->ps().get_tree_edits_text()) + "')");
      u->P->close_now();
      u->P = nullptr;
      return true;
    }
    if (st == gs::api::JobState::kReady && !u->h.saw("command:solver.go")) {
      u->P->command("solver.go");
      return false;
    }
    // The stub trains until the stop conditions (600 s): a few seconds of Go, then Stop.
    if (st == gs::api::JobState::kRunning && u->h.waited() >= 30 && !u->h.saw("command:solver.stop"))
      u->P->command("solver.stop");
    if (u->h.waited() == 590)
      u->h.info("mc21b-solve-state", "job state " + std::to_string(int(st)));
    if (st != gs::api::JobState::kFinished && st != gs::api::JobState::kStopped) return false;
    u->P->command("view.tab.browser");
    u->P->workspace()->browser().go_to("F/F/F/R250/F");
    return true;
  }, 600);
  add("mc21b-browser", [u] {
    if (u->lost("mc21b-browser")) return true;
    auto& b = u->P->workspace()->browser();
    if (b.loading() || !b.snapshot() || u->h.waited() < 3) return false;
    u->start();
    u->P->command("tree.edit_spot");
    u->need(u->ed().visible(), "Edit this spot… opened the editor");
    return true;
  });
  add("mc21b-browser-editor", [u] {
    if (u->lost("mc21b-browser-editor") || !u->win()) return true;
    if (!u->m().idle() || u->h.waited() < 2) return false;
    u->need(u->m().path() == "F/F/F/R250/F" && !u->m().read_only(), "at the browser's node (" + u->m().path() + ")");
    u->h.record("mc21b-browser", u->ok, u->verdict("browser node -> editor at " + u->m().path()));
    u->h.shot(u->win()->window(), "mc21b_editor_from_browser_light.png");
    u->ed().request_cancel();
    u->P->close_now();
    u->P = nullptr;
    return true;
  });
}

}  // namespace

const GateStepRegistration kGateSteps(2500, "mc21b", add_mc21b_steps);

}  // namespace isolver
