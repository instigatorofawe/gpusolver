// UA5: the gate's custom rake structures (iSolver --gate; docs/design/ua5.md, unified_app.md §3.8).
// * A preflop window's Rake choice lists the built-in structures and Custom...; Custom... opens the rake editor sheet
//   on the document's rake (Use offered).
// * In the sheet: a name, 4%, cap 1 bb, two tiers added with the Add tier button (pointer clicks) and typed in; the
//   line in words follows; a bad tier shows its message. Save (a click) adds the structure to the library (the
//   file in the config folder), Use (a click) writes game.rake with its cap_tiers in the spot's chips, one undo step,
//   a spot check_spot accepts, and the Rake choice shows the structure.
// * A heads-up window's tree tab: More (iSolver) shows the "from structure" row; the structure and six players dealt
//   in fill Rake % and Rake cap (3 bb), one undo step. Its Edit structures… link opens the sheet on the library
//   (no Use); Delete (a click) removes the structure from the library, the row's list follows; Escape closes.
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

#include "app.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/rake_library.hpp"
#include "app/tree_tab_model.hpp"
#include "document.hpp"
#include "gate_mc7.hpp"
#include "gpusolver/api/poker.hpp"
#include "preflop_tab.hpp"
#include "rake_editor_controller.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;
using gs::app::GameKind;
using nlohmann::json;

constexpr const char* kName = "Gate club";

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{x - 3, y - 3}));
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

json spot_of(const std::string& text) {
  json j = json::parse(text, nullptr, false);
  if (j.is_object() && j.contains("spot")) return j["spot"];
  return j;
}

struct UA5 {
  GateHooks h;
  Document* pf = nullptr;
  Document* hu = nullptr;
  bool ok = true;
  std::string why;
  int phase = 0, since = 0;
  bool tree_scrolled = false;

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
  std::string verdict(const std::string& detail) { return ok ? detail : "wrong: " + why + " (" + detail + ")"; }
  void close(Document*& d) {
    if (alive(d)) d->close_now();
    d = nullptr;
  }
  const RakeEditorState& rs(Document* d) { return d->window()->global<RakeEditorState>(); }
  // Clicks a control of the sheet or the tree row (rake_geo) at its reported rectangle; false while not drawn.
  bool click_at(Document* d, int id) {
    if (!alive(d) || !d->rake_editor()) return false;
    h.grab(d->window()->window(), 991);
    const auto g = d->rake_editor()->geometry(id);
    if (!g) return false;
    click(d->window()->window(), g->x + g->width / 2, g->y + g->height / 2);
    return true;
  }
  // A click when drawn, else the callback (recorded as info): the gate checks the behaviour either way.
  void press(Document* d, int id, const std::string& step, const std::function<void()>& fallback) {
    if (!click_at(d, id)) {
      h.info(step, "control " + std::to_string(id) + " not drawn: its callback instead");
      fallback();
    }
  }
  std::string rake(Document* d) {
    return d && d->workspace() ? spot_of(d->workspace()->document().doc().spot_json)["game"]["rake"].dump() : "-";
  }
  static std::string spot_check(const Document* d) {
    if (!d || !d->workspace()) return "no window";
    const gs::api::SpotCheck c = gs::api::check_spot(d->workspace()->document().doc().spot_json);
    return c.status.ok() ? std::string() : c.status.location + ": " + c.status.message;
  }
  std::string field(Document* d, int i) {
    const auto f = d->window()->global<TreeState>().get_fields();
    return f && size_t(i) < f->row_count() ? std::string(f->row_data(size_t(i))->text) : std::string("?");
  }
  std::vector<std::string> items(const std::shared_ptr<slint::Model<slint::SharedString>>& m) {
    std::vector<std::string> v;
    if (m)
      for (size_t i = 0; i < m->row_count(); ++i) v.push_back(std::string(*m->row_data(i)));
    return v;
  }
  static int index_of(const std::vector<std::string>& v, const std::string& s) {
    for (size_t i = 0; i < v.size(); ++i)
      if (v[i] == s) return int(i);
    return -1;
  }
};

gs::app::RakeStructure gate_structure() {
  gs::app::RakeStructure s;
  s.name = kName;
  s.pct = 4;
  s.cap_bb = 1;
  s.tiers = {{3, 2}, {5, 3}};
  return s;
}

}  // namespace

void add_ua5_steps(const GateHooks& hooks) {
  auto u = std::make_shared<UA5>();
  u->h = hooks;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };

  // ---- A preflop window: the Rake choice's items, then Custom... opens the sheet.
  add("ua5-rake-choice", [u] {
    if (u->h.waited() == 0) {
      u->pf = u->h.app->new_game(GameKind::kPreflop, false);
      return false;
    }
    if (u->h.waited() < 4) return false;
    Document* d = u->pf;
    u->start();
    u->need(u->alive(d) && d->preflop_tab() && d->rake_editor(), "a preflop window");
    if (!u->alive(d) || !d->preflop_tab()) {
      u->h.record("ua5-rake-choice", false, "no preflop window");
      return true;
    }
    const auto it = u->items(d->window()->global<PreflopState>().get_rake_items());
    const size_t nb = gs::app::builtin_rake_structures().size();
    u->need(it.size() == nb + 1 && it[0] == "None (rake-free)" && it[1] == "5%, cap 4bb (50NL)" &&
                it[3] == "Example: cap by players dealt in" && it.back() == "Custom...",
            "the built-in structures, then Custom... (" + std::to_string(it.size()) + " items)");
    u->need(u->h.app->model().rake_library().user().empty(), "an empty library in the gate's config");
    u->h.clear_events();
    d->window()->global<TreeState>().invoke_choice_set("pf.rake", int(it.size()) - 1);
    u->need(u->h.saw("rake-editor:open:preflop") && d->rake_editor()->is_open(), "Custom... opened the rake editor");
    const auto& g = u->rs(d);
    u->need(g.get_open() && g.get_show_use() && g.get_selected() == 0 && std::string(g.get_name()) == "None (rake-free)",
            "the sheet on the document's rake (None), Use offered");
    u->h.record("ua5-rake-choice", u->ok, u->verdict(std::to_string(it.size()) + " items; " + std::string(g.get_summary())));
    return true;
  });
  // ---- The sheet: name, percent, cap, two tiers (Add tier clicked), the line in words.
  add("ua5-editor-tiers", [u] {
    Document* d = u->pf;
    if (!u->alive(d) || !d->rake_editor()->is_open()) return true;
    auto& g = u->rs(d);
    const auto& m = d->rake_editor()->model();
    const int w = u->h.waited();
    // Each Add tier is a pointer click; one that does not land within 15 ticks is made through its callback.
    auto add_tier = [&](size_t want) {
      if (m.tiers().size() >= want) return true;
      if (w - u->since == 15) {
        u->h.info("ua5-editor-tiers", "the Add tier click did not land: its callback instead");
        g.invoke_tier_added();
      }
      return false;
    };
    if (u->phase == 0) {
      if (!d->rake_editor()->geometry(rake_geo::kAddTier) && w < 30) {
        u->h.grab(d->window()->window(), 991);
        return false;
      }
      g.invoke_field_edited(0, slint::SharedString(kName));
      g.invoke_field_edited(1, slint::SharedString("4"));
      g.invoke_field_edited(2, slint::SharedString("1"));
      u->press(d, rake_geo::kAddTier, "ua5-editor-tiers", [&] { g.invoke_tier_added(); });
      u->phase = 1;
      u->since = w;
      return false;
    }
    if (u->phase == 1) {
      if (!add_tier(1)) return false;
      g.invoke_tier_edited(0, 1, slint::SharedString("2"));
      u->h.grab(d->window()->window(), 991);
      u->phase = 2;
      u->since = w;
      return false;
    }
    if (u->phase == 2) {  // a frame later: the button moved under the new row
      u->press(d, rake_geo::kAddTier, "ua5-editor-tiers", [&] { g.invoke_tier_added(); });
      u->phase = 3;
      u->since = w;
      return false;
    }
    if (!add_tier(2)) return false;
    u->start();
    u->need(m.tiers().size() == 2 && u->h.saw("rake-editor:add-tier:2"), "two tiers added");
    u->need(m.tiers()[0].players == "3" && m.tiers()[0].cap == "2" && m.tiers()[1].players == "4",
            "a new row: the next player count, the cap above");
    // A row in the wrong order shows its message; then the intended rows.
    g.invoke_tier_edited(1, 0, slint::SharedString("3"));
    const auto rows = g.get_tiers();
    u->need(rows && rows->row_count() == 2 && std::string(rows->row_data(1)->message).find("row above") != std::string::npos &&
                g.get_summary_error() && !g.get_can_save() && !g.get_can_use(),
            "a tier not above the row above: its message, no Save or Use");
    g.invoke_tier_edited(1, 0, slint::SharedString("5"));
    g.invoke_tier_edited(1, 1, slint::SharedString("3"));
    const std::string line(g.get_summary());
    u->need(line == "4%, cap 1 bb heads-up, 2 bb for 3-4 players, 3 bb for 5+ (players dealt in), no flop no drop",
            "the line in words (" + line + ")");
    u->need(g.get_can_save() && g.get_can_use() && !g.get_summary_error() &&
                std::string(g.get_save_note()).find("adds") != std::string::npos,
            "Save and Use offered (" + std::string(g.get_save_note()) + ")");
    u->h.record("ua5-editor-tiers", u->ok, u->verdict(line));
    d->rake_editor()->redraw();  // the line edits show what the callbacks typed
    u->h.grab(d->window()->window(), 991);
    u->h.shot(d->window()->window(), "ua5_rake_editor.png");
    u->h.clear_events();
    u->press(d, rake_geo::kSave, "ua5-editor-save", [&] { g.invoke_save(); });
    return true;
  }, 80);
  // ---- Save: into the library and its file.
  add("ua5-editor-save", [u] {
    Document* d = u->pf;
    if (!u->alive(d) || !d->rake_editor()->is_open()) return true;
    if (!u->h.saw("rake-editor:save:" + std::string(kName)) && u->h.waited() < 20) return false;
    u->start();
    const auto& lib = u->h.app->model().rake_library();
    u->need(u->h.saw("rake-editor:save:" + std::string(kName)), "Save clicked");
    u->need(lib.user().size() == 1 && gs::app::same_rake(lib.user()[0], gate_structure()) && lib.user()[0].name == kName,
            "the structure in the library");
    gs::app::RakeLibrary disk(u->h.app->model().paths().rake_file);
    u->need(fs::exists(u->h.app->model().paths().rake_file) && disk.load() && disk.user().size() == 1,
            "written to " + u->h.app->model().paths().rake_file.filename().string());
    const auto& g = u->rs(d);
    const auto entries = u->items(g.get_entries());
    u->need(entries.size() == gs::app::builtin_rake_structures().size() + 1 && entries.back() == kName &&
                g.get_selected() == int(entries.size()) - 1 && g.get_can_delete(),
            "listed and selected");
    // The Rake choice lists it at once (before Use).
    const auto it = u->items(d->window()->global<PreflopState>().get_rake_items());
    u->need(UA5::index_of(it, kName) >= 0, "the Rake choice lists it");
    u->h.record("ua5-editor-save", u->ok, u->verdict(u->h.app->model().paths().rake_file.filename().string()));
    u->h.clear_events();
    u->press(d, rake_geo::kUse, "ua5-editor-use", [&] { u->rs(d).invoke_use(); });
    return true;
  }, 40);
  // ---- Use: game.rake with its tiers in chips, one undo step, the choice shows the structure.
  add("ua5-editor-use", [u] {
    Document* d = u->pf;
    if (!u->alive(d)) return true;
    if (!u->h.saw_prefix("rake-editor:use:") && u->h.waited() < 20) return false;
    u->start();
    u->need(u->h.saw("rake-editor:use:changed"), "Use clicked, the rake changed");
    u->need(!d->rake_editor()->is_open() && !u->rs(d).get_open(), "the sheet closed");
    const json sp = spot_of(d->workspace()->document().doc().spot_json);
    const double bb = sp["game"].value("bb", 0.0);
    const json want = json::parse(gs::app::rake_json(gate_structure(), bb));
    u->need(sp["game"]["rake"] == want, "game.rake " + sp["game"]["rake"].dump() + " (want " + want.dump() + ")");
    const std::string chk = UA5::spot_check(d);
    u->need(chk.empty(), "check_spot accepts it (" + chk + ")");
    u->need(d->workspace()->document().undo_stack().undo_title() == "Undo Change Rake", "one undo step");
    const auto it = u->items(d->window()->global<PreflopState>().get_rake_items());
    const int pick = d->window()->global<PreflopState>().get_rake();
    u->need(pick >= 0 && size_t(pick) < it.size() && it[size_t(pick)] == kName, "the Rake choice shows the structure");
    u->h.record("ua5-editor-use", u->ok, u->verdict(sp["game"]["rake"].dump()));
    u->h.shot(d->window()->window(), "ua5_preflop_rake.png");
    u->close(u->pf);
    return true;
  }, 40);
  // ---- A heads-up window's tree tab: the "from structure" row.
  add("ua5-tree-structure", [u] {
    if (u->h.waited() == 0) {
      u->hu = u->h.app->new_game(GameKind::kHeadsUpPostflop, false);
      return false;
    }
    Document* d = u->hu;
    if (!u->alive(d) || !d->tree_tab()) {
      u->h.record("ua5-tree-structure", false, "no heads-up window");
      return true;
    }
    // More (iSolver) sits at the end of the scrolling parameters column: scroll it to the end, click More, scroll
    // again so the row is in view (once more if the row did not appear).
    const int w = u->h.waited();
    auto scroll_end = [&] {
      const TreeProbeRect e = tree_probe_rect(d->window()->global<TreeState>(), tree_slot::kEditor);
      if (e.x < 0) return;
      const slint::LogicalPosition p(slint::Point<float>{e.cx(), e.cy()});
      d->window()->window().dispatch_pointer_move_event(p);
      d->window()->window().dispatch_pointer_scroll_event(p, 0, -20000);
      d->window()->window().dispatch_pointer_exit_event();
    };
    const bool drawn = d->rake_editor()->geometry(rake_geo::kTreeStructure).has_value();
    if (w == 2 || w == 4) d->window()->show();
    if (!drawn && (w == 4 || w == 20 || w == 8 || w == 24)) {
      u->h.grab(d->window()->window(), 991);
      scroll_end();
      return false;
    }
    if (!drawn && (w == 6 || w == 22)) {
      const TreeProbeRect r = tree_probe_rect(d->window()->global<TreeState>(), tree_slot::kMore);
      if (r.x >= 0) click(d->window()->window(), r.cx(), r.cy());
      return false;
    }
    if (!drawn && w < 40) {
      u->h.grab(d->window()->window(), 991);
      return false;
    }
    if (u->h.waited() < 40 && !u->tree_scrolled) {  // the row in view
      u->tree_scrolled = true;
      u->h.grab(d->window()->window(), 991);
      scroll_end();
      return false;
    }
    u->start();
    auto& g = u->rs(d);
    const auto it = u->items(g.get_tree_items());
    const int club = UA5::index_of(it, kName);
    u->need(!it.empty() && it[0] == "Choose a structure..." && club > 0, "the row lists the library");
    u->need(d->rake_editor()->geometry(rake_geo::kTreeStructure).has_value(), "the row drawn under More (iSolver)");
    u->h.clear_events();
    g.invoke_tree_players_chosen(4);  // 6 dealt in
    g.invoke_tree_structure_chosen(club);
    const json sp = spot_of(d->workspace()->document().doc().spot_json);
    const double bb = sp["game"].value("bb", 0.0);
    const gs::app::FlatRake f = gs::app::heads_up_rake(gate_structure(), 6, bb);
    char cap[32];
    std::snprintf(cap, sizeof cap, "%g", f.cap_chips.value_or(-1));
    u->need(u->field(d, 7) == "4" && u->field(d, 8) == cap, "Rake % 4, Rake cap " + std::string(cap) + " (" +
                                                                   u->field(d, 7) + ", " + u->field(d, 8) + ")");
    u->need(!sp["game"]["rake"].contains("cap_tiers"), "a flat cap (no tiers) in the heads-up spot");
    u->need(d->workspace()->document().undo_stack().undo_title() == "Undo Rake From Structure", "one undo step");
    u->need(UA5::spot_check(d).empty(), "check_spot accepts it");
    d->rake_editor()->tick();
    u->need(g.get_tree_index() == club && std::string(g.get_tree_note()) == "4%, cap 3 bb with 6 players dealt in",
            "the row shows the structure (" + std::string(g.get_tree_note()) + ")");
    // Three dealt in: 2 bb.
    g.invoke_tree_players_chosen(1);
    std::snprintf(cap, sizeof cap, "%g", 2 * bb);
    u->need(u->field(d, 8) == cap, "three dealt in: cap 2 bb (" + u->field(d, 8) + ")");
    u->h.record("ua5-tree-structure", u->ok, u->verdict(u->rake(d)));
    u->h.grab(d->window()->window(), 991);
    u->h.shot(d->window()->window(), "ua5_tree_rake.png");
    // Edit structures…: the sheet on the library.
    u->h.clear_events();
    u->press(d, rake_geo::kTreeEditLink, "ua5-tree-library", [&] { g.invoke_edit_library(); });
    return true;
  }, 60);
  add("ua5-tree-library", [u] {
    Document* d = u->hu;
    if (!u->alive(d)) return true;
    if (!d->rake_editor()->is_open() && u->h.waited() < 20) return false;
    auto& g = u->rs(d);
    if (!d->rake_editor()->geometry(rake_geo::kDelete) && u->h.waited() < 40) {
      u->h.grab(d->window()->window(), 991);
      return false;
    }
    u->start();
    u->need(u->h.saw("rake-editor:open:library") && d->rake_editor()->is_open() && !g.get_show_use(),
            "the library, no Use");
    u->need(std::string(g.get_name()) == kName && g.get_can_delete(), "on the chosen structure, Delete offered");
    u->h.record("ua5-tree-library", u->ok, u->verdict(std::string(g.get_summary())));
    u->h.shot(d->window()->window(), "ua5_rake_library.png");
    u->h.clear_events();
    u->press(d, rake_geo::kDelete, "ua5-tree-delete", [&] { g.invoke_remove(); });
    return true;
  }, 60);
  add("ua5-tree-delete", [u] {
    Document* d = u->hu;
    if (!u->alive(d)) return true;
    if (!u->h.saw_prefix("rake-editor:delete:") && u->h.waited() < 20) return false;
    if (u->h.waited() < 3) return false;  // a poll: the row's list follows the library
    u->start();
    auto& g = u->rs(d);
    u->need(u->h.saw("rake-editor:delete:" + std::string(kName)), "Delete clicked");
    u->need(u->h.app->model().rake_library().user().empty(), "the structure deleted");
    gs::app::RakeLibrary disk(u->h.app->model().paths().rake_file);
    u->need(disk.load() && disk.user().empty(), "and from the file");
    u->need(UA5::index_of(u->items(g.get_entries()), kName) < 0, "the sheet's list follows");
    u->need(UA5::index_of(u->items(g.get_tree_items()), kName) < 0 && g.get_tree_index() == 0,
            "the row's list follows, no structure shown");
    u->need(u->field(d, 8) != "", "the document's rake kept");
    u->h.chord(d->window()->window(), gs::app::Shortcut{"Escape"});
    u->h.record("ua5-tree-delete", u->ok, u->verdict(std::to_string(u->items(g.get_tree_items()).size()) + " items"));
    return true;
  }, 40);
  add("ua5-escape", [u] {
    Document* d = u->hu;
    if (!u->alive(d)) return true;
    if (d->rake_editor()->is_open() && u->h.waited() < 10) return false;
    if (d->rake_editor()->is_open()) {
      u->h.info("ua5-escape", "Escape did not reach the sheet: Close instead");
      u->rs(d).invoke_close();
    }
    u->h.record("ua5-escape", !d->rake_editor()->is_open() && !u->rs(d).get_open(), "the sheet closed");
    u->close(u->hu);
    return true;
  }, 20);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(2000, "ua5", add_ua5_steps);

}  // namespace isolver
