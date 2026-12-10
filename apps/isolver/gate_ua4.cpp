// UA4: the gate's 3-way postflop checks (iSolver --gate; docs/design/ua4.md, unified_app.md §3.1-§3.6).
// * A three-handed blueprint (synthetic buckets, made on a helper thread) opened from its file: at its 3-way flop the
//   Browser lists the pot's three seats with 3-way equity, the strip's badge says "≈ abstracted" and "3-way pot", and
//   the heads-up-only views are off with "(heads-up pots only)" in their menu titles.
// * File ▸ New ▸ NLHE 3-way postflop (the game chooser's third row): the 3-way setup tab, a range edit with undo, the
//   synthetic abstraction, Build and Go on nlhe_mccfr (two iterations), then the Browser at the root (three panels,
//   the badge in the node panel, equity) and after a postflop fold (the folded seat marked, still three panels).
#include <atomic>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <thread>

#include "app.hpp"
#include "app/commands.hpp"
#include "app/game_chooser.hpp"
#include "app/live_seats.hpp"
#include "app/three_way.hpp"
#include "document.hpp"
#include "gate_mc7.hpp"
#include "gate_steps.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "threeway_tab.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;
using gs::app::GameKind;
using nlohmann::json;

// The three-handed blueprint's spot: SB, BB and BTN at 20bb with the 6-max preflop rules, a heads-up entry (one size a
// street) and preflop_scope.md §2.5's coarse three-way entry.
void three_handed(json& s) {
  json pre = s["tree"]["preflop"];
  json hu = s["tree"]["postflop"][0];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : hu["tree"]["sizes"][st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  hu["tree"]["raise_cap"] = {1, 1, 1};
  hu["when"] = {{"players", 2}};
  json t3 = {{"kind", "sizes"}, {"syntax", "engine"}};
  for (const char* st : {"flop", "turn", "river"})
    t3["sizes"][st] = {{{"role", "OOP"}, {"bet", "50%"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "50%"}, {"raise", "a"}}};
  s["seats"] = json::array({{{"id", "SB"}, {"stack", 2000}}, {{"id", "BB"}, {"stack", 2000}},
                            {{"id", "BTN"}, {"stack", 2000}}});
  s["start"] = {{"street", "preflop"}};
  s["tree"] = {{"kind", "rules"},
               {"max_postflop_players", 3},
               {"preflop", pre},
               {"postflop", json::array({hu, {{"when", {{"players", 3}}}, {"tree", t3}}})}};
}

struct UA4 {
  GateHooks h;
  fs::path bp_file;
  struct Made {
    std::atomic<bool> done{false};
    std::string error;
  };
  std::shared_ptr<Made> made = std::make_shared<Made>();
  std::thread maker;
  std::string make_error;
  Document* bp = nullptr;    // the opened blueprint
  Document* host = nullptr;  // File ▸ New is chosen from it
  Document* tw = nullptr;    // the new 3-way window
  std::set<Document*> before;
  std::string flop;          // the blueprint's 3-way flop
  std::string path;          // the 3-way solve's line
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
  std::string verdict(const std::string& detail) { return ok ? detail : "wrong: " + why + " (" + detail + ")"; }
  void mark() {
    before.clear();
    for (auto* d : h.app->documents()) before.insert(d);
  }
  Document* newest() const {
    Document* n = nullptr;
    for (auto* d : h.app->documents())
      if (!before.count(d) && !d->closing()) n = d;
    return n;
  }
  void close(Document*& d) {
    if (alive(d)) d->close_now();
    d = nullptr;
  }
  bool settled(Document* d, const std::string& at) const {
    const auto* s = d->browser().snapshot();
    return s && !d->browser().loading() && s->node().header.path == at;
  }
  // The Browser's seat panels, "BB: 33.1%" each.
  static std::string panels(Document* d) {
    const auto seats = d->window()->global<ViewsBridge>().get_node_seats();
    std::string out;
    for (size_t i = 0; seats && i < seats->row_count(); ++i)
      out += (out.empty() ? "" : ", ") + std::string(seats->row_data(i)->name) + " " +
             std::string(seats->row_data(i)->equity);
    return out;
  }
  // The heads-up-only views at this node: disabled, their titles saying why.
  void heads_up_only_off(Document* d) {
    for (const char* id : {"analysis.runouts", "analysis.node_locking", "analysis.solve_exact"}) {
      const MenuState m = d->menu_state(id);
      need(!m.enabled || std::string(id) == "analysis.node_locking", std::string(id) + " off");
      need(m.title.ends_with("(heads-up pots only)"), std::string(id) + " says why (" + m.title + ")");
    }
    need(!d->window()->global<ViewsBridge>().get_runouts_shown(), "no runout strip");
    // Invoked while off (its key): the status line gives the sentence (gui_contracts.md §4.21).
    d->command("analysis.runouts");
    const std::string status(d->window()->get_status_message());
    need(status.starts_with("Runouts is for heads-up pots: this node is in a 3-way pot"),
         "the status line says why (" + status + ")");
  }
};

// From `path` ("" = the root), the first action of `kind`; "" when none.
std::string child_by_kind(gs::api::Solution& s, const std::string& path, gs::api::ActionKind kind) {
  gs::api::NodeQuery q;
  q.path = path;
  q.fields = 0;
  const gs::api::NavResult r = s.navigate(q);
  if (!r.status.ok()) return {};
  for (const auto& a : r.node.header.actions)
    if (a.kind == kind) return path.empty() || path == "-" ? a.token : path + "/" + a.token;
  return {};
}

}  // namespace

void add_ua4_steps(const GateHooks& hooks) {
  auto u = std::make_shared<UA4>();
  u->h = hooks;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };

  // ---- A three-handed blueprint's 3-way flop, opened from its file.
  add("ua4-make", [u] {
    if (!u->maker.joinable() && !u->made->done) {
      u->bp_file = u->h.docs / "ua4_3handed_blueprint.isol";
      const fs::path src(GPUSOLVER_SOURCE_DIR);
      u->maker = std::thread([made = u->made, file = u->bp_file, src] {
        const json opts = {{"mode", "deterministic"},
                           {"traversals_per_iteration", 2048},
                           {"batch", 128},
                           {"seed", 5},
                           {"value_deals", 1024},
                           {"metric_deals", 1024},
                           {"showdown", "dealt"},
                           {"abstraction", {{"fingerprint", "synthetic:mod:8,8,8"}}},
                           {"buckets", {{"flop", 8}, {"turn", 8}, {"river", 8}}}};
        made->error = make_gate_solution(src / "schemas/examples/v2/6max_100bb_blueprint.ispot", opts, file,
                                         three_handed);
        made->done = true;
      });
    }
    if (!u->made->done) return false;
    u->maker.join();
    u->make_error = u->made->error;
    u->h.record("ua4-make", u->make_error.empty(),
                u->make_error.empty() ? "3-handed blueprint (20bb, synthetic buckets) saved" : u->make_error);
    return true;
  }, 3000);
  add("ua4-open-blueprint", [u] {
    if (!u->make_error.empty()) {
      u->h.record("ua4-open-blueprint", false, "no file (see ua4-make)");
      return true;
    }
    u->bp = u->h.app->open_path(u->bp_file);
    if (u->alive(u->bp)) u->bp->window()->window().set_size(slint::LogicalSize({1280.0f, 900.0f}));
    u->h.record("ua4-open-blueprint", u->alive(u->bp), u->alive(u->bp) ? "opened " + u->bp_file.filename().string()
                                                                      : "File ▸ Open made no window");
    return true;
  });
  add("ua4-bp-preflop", [u] {
    Document* d = u->bp;
    if (!u->alive(d)) return true;
    const auto ph = d->workspace()->loader().phase();
    if (ph == gs::app::SolutionLoader::Phase::kFailed) {
      u->h.record("ua4-bp-preflop", false, "the open failed: " + d->workspace()->loader().error().message);
      u->close(u->bp);
      return true;
    }
    if (ph != gs::app::SolutionLoader::Phase::kOpen || !d->browser().snapshot() || d->browser().loading() ||
        u->h.waited() < 2)
      return false;
    u->start();
    u->need(d->workspace()->preflop() && !d->workspace()->three_way() && d->workspace()->seat_count() == 3,
            "a 3-seat preflop document");
    // BTN raises, SB and BB call: the flop three-handed.
    std::string p;
    if (const auto sol = d->browser().source()) {
      p = child_by_kind(*sol, "", gs::api::ActionKind::kRaise);
      if (!p.empty()) p = child_by_kind(*sol, p, gs::api::ActionKind::kCall);
      if (!p.empty()) p = child_by_kind(*sol, p, gs::api::ActionKind::kCall);
    }
    u->need(!p.empty(), "a raise and two calls");
    u->flop = p.empty() ? std::string() : p + "/DQsJh2h";
    u->h.record("ua4-bp-preflop", u->ok, u->verdict(d->workspace()->window_title() + " -> " + u->flop));
    if (!u->flop.empty()) d->browser().go_to(u->flop);
    return true;
  }, 600);
  add("ua4-bp-flop", [u] {
    Document* d = u->bp;
    if (!u->alive(d) || u->flop.empty()) return true;
    if ((!u->settled(d, u->flop) || u->h.waited() < 3) && u->h.waited() < 400) return false;
    u->start();
    const auto* s = d->browser().snapshot();
    u->need(u->settled(d, u->flop), "at " + u->flop);
    if (s) {
      const auto& n = s->node();
      u->need(n.status.ok() && n.flags.pot_players == 3 && n.pot_seats.size() == 3, "a pot of three");
      const auto seats = d->window()->global<ViewsBridge>().get_node_seats();
      const size_t rows = seats ? seats->row_count() : 0;
      u->need(rows == 3, "three seat panels (" + std::to_string(rows) + ")");
      for (size_t i = 0; i < rows; ++i)
        u->need(!std::string(seats->row_data(i)->equity).empty(), "equity in panel " + std::to_string(i));
      const std::string badge(d->window()->global<PreflopState>().get_badge_text());
      u->need(badge.find("≈ abstracted") != std::string::npos && badge.find("3-way pot") != std::string::npos,
              "the badge (" + badge + ")");
      u->heads_up_only_off(d);
    }
    u->h.record("ua4-bp-flop", u->ok, u->verdict(UA4::panels(d)));
    u->h.shot(d->window()->window(), "ua4_blueprint_3way_flop.png");
    u->close(u->bp);
    return true;
  }, 420);

  // ---- File ▸ New ▸ NLHE 3-way postflop, a brief standalone solve, the Browser.
  add("ua4-new", [u] {
    u->host = u->alive(u->h.doc) ? u->h.doc : u->h.app->frontmost();
    if (!u->alive(u->host)) {
      u->h.record("ua4-new", false, "no window to choose from");
      return true;
    }
    if (u->h.waited() == 0) {
      u->host->window()->show();
      u->h.app->note_activated(*u->host);
      u->h.clear_events();
      u->mark();
      u->host->command("file.new");
      return false;
    }
    if (!u->host->game_chooser_open()) return u->h.waited() > 40;
    const gs::app::GameChooser* c = u->host->game_chooser();
    if (c && c->selected_kind() != GameKind::kThreeWayPostflop) {
      u->host->window()->global<GameChooserState>().invoke_row_clicked(2);  // the third row (as a click)
      return false;
    }
    u->h.chord(u->host->window()->window(), gs::app::Shortcut{"Return"});
    return true;
  }, 60);
  add("ua4-new-window", [u] {
    if (!u->h.saw_prefix("game-chosen:") && u->h.waited() < 60) return false;
    u->tw = u->newest();
    u->start();
    u->need(u->h.saw("game-chosen:3way_postflop:new"), "the chooser opened NLHE 3-way postflop");
    Document* d = u->tw;
    u->need(u->alive(d) && d->workspace()->three_way() && d->three_way_tab() && !d->preflop_tab(),
            "a 3-way window, its setup tab");
    if (u->alive(d)) {
      u->need(d->game_kind() == GameKind::kThreeWayPostflop && d->window()->get_three_way(), "the 3-way kind");
      u->need(gs::api::check_spot(d->workspace()->document().doc().spot_json).status.ok(), "a valid spot");
      u->need(d->workspace()->engine_id() == "nlhe_mccfr", "nlhe_mccfr (" + d->workspace()->engine_id() + ")");
      d->window()->window().set_size(slint::LogicalSize({1280.0f, 900.0f}));
    }
    u->h.record("ua4-new-window", u->ok,
                u->verdict(u->alive(d) ? d->workspace()->window_title() : std::string("-")));
    return true;
  }, 80);
  add("ua4-setup", [u] {
    Document* d = u->tw;
    if (!u->alive(d) || !d->three_way_tab()) return true;
    if (u->h.waited() < 3) return false;
    using F = gs::app::ThreeWayTabModel;
    auto& ts = d->window()->global<TreeState>();
    auto& tws = d->window()->global<ThreeWayState>();
    auto field = [&](int i) {
      const auto f = ts.get_fields();
      return f && size_t(i) < f->row_count() ? std::string(f->row_data(size_t(i))->text) : std::string("?");
    };
    auto edit = [&](int i, const std::string& t) {
      ts.invoke_field_edited(i, slint::SharedString(t));
      ts.invoke_field_done(i);
    };
    u->start();
    u->need(field(F::kBoard) == "QsJh2h" && field(F::kPot) == "9", "board and pot (" + field(F::kBoard) + ")");
    const auto labels = tws.get_seat_labels();
    u->need(labels && labels->row_count() == 3 && std::string(labels->row_data(0).value_or("")) == "OOP (SB)",
            "three seat groups");
    // An invalid range blocks Build with the reason; a narrow one fixes it (one undo step). Narrow ranges keep the
    // exact 3-way equity quick.
    edit(F::kRange1, "ZZ+");
    u->need(std::string(ts.get_blocked_text()).starts_with("Fix: MID (BB) range"), "Build blocked by the range");
    edit(F::kRange0, "TT+,AQs+,AK");
    edit(F::kRange1, "88+,AJs+,KQs,AQo+");
    edit(F::kRange2, "66+,ATs+,KJs+,QJs,AJo+,KQo");
    u->need(std::string(ts.get_blocked_text()).empty(), "the ranges took");
    u->need(d->workspace()->document().undo_stack().undo_title() == "Undo Edit IP (BTN) range", "an undo step");
    // The synthetic abstraction (nothing to build) and two iterations.
    d->workspace()->document().update("Gate Options", [](gs::app::SpotDocument& doc) {
      doc.engine->options_json =
          R"({"mode":"deterministic","traversals_per_iteration":1024,"batch":128,"seed":5,)"
          R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"value_deals":2048,"value_seconds":0,)"
          R"("metric_deals":2048})";
    });
    d->three_way_tab()->refresh();
    edit(F::kMaxSeconds, "");
    edit(F::kMaxIterations, "2");
    u->need(std::string(tws.get_abstraction_state()) == "Synthetic", "Synthetic (" +
                                                                         std::string(tws.get_abstraction_state()) + ")");
    u->need(std::string(tws.get_target_unit()) == "% pot", "the target in % pot");
    u->h.record("ua4-setup", u->ok, u->verdict(std::string(tws.get_spot_line())));
    u->h.shot(d->window()->window(), "ua4_setup_tab.png");
    u->h.clear_events();
    d->command("tree.build");
    return true;
  }, 40);
  add("ua4-solve", [u] {
    Document* d = u->tw;
    if (!u->alive(d)) return true;
    auto& w = *d->workspace();
    const auto st = w.job().state();
    if (st == gs::api::JobState::kFailed) {
      u->h.record("ua4-solve", false, "failed: " + w.job().progress().error.message);
      return true;
    }
    if (st == gs::api::JobState::kReady && !u->h.saw("command:solver.go")) {
      d->command("solver.go");
      return false;
    }
    if (st != gs::api::JobState::kFinished && st != gs::api::JobState::kStopped) return false;
    u->start();
    u->need(w.job().engine_id() == "nlhe_mccfr", "the real engine (" + w.job().engine_id() + ")");
    const std::string metric(d->window()->global<ThreeWayState>().get_metric_text());
    u->need(metric.ends_with("% pot"), "the sampled exploitability in % pot (" + metric + ")");
    u->need(w.job().status_line().find("% pot") != std::string::npos, "the status line (" + w.job().status_line() + ")");
    u->h.record("ua4-solve", u->ok,
                u->verdict("it " + std::to_string(w.job().progress().iteration) + ", " + metric));
    u->h.shot(d->window()->window(), "ua4_setup_solved.png");
    d->command("view.tab.browser");
    return true;
  }, 3000);
  add("ua4-browse-root", [u] {
    Document* d = u->tw;
    if (!u->alive(d)) return true;
    const auto* s = d->browser().snapshot();
    if ((!s || d->browser().loading() || u->h.waited() < 3) && u->h.waited() < 300) return false;
    u->start();
    u->need(s != nullptr, "a node");
    if (s) {
      const auto& n = s->node();
      u->need(n.seats.size() == 3 && gs::app::three_way_pot(n), "a 3-way root");
      const auto& vb = d->window()->global<ViewsBridge>();
      const auto seats = vb.get_node_seats();
      const size_t rows = seats ? seats->row_count() : 0;
      u->need(rows == 3, "three seat panels (" + std::to_string(rows) + ")");
      if (rows == 3)
        u->need(std::string(seats->row_data(0)->name).starts_with("OOP") &&
                    std::string(seats->row_data(1)->name).starts_with("MID") &&
                    std::string(seats->row_data(2)->name).starts_with("IP"),
                "OOP, MID, IP");
      for (size_t i = 0; i < rows; ++i)
        u->need(!std::string(seats->row_data(i)->equity).empty(), "equity in panel " + std::to_string(i));
      const std::string note(vb.get_node_strategy_note());
      u->need(note.starts_with("≈ abstracted"), "the badge in the node panel (" + note + ")");
      u->heads_up_only_off(d);
      // OOP checks, MID bets.
      u->path = n.header.path == "-" ? std::string() : n.header.path;
      for (const auto& a : n.header.actions)
        if (a.kind == gs::api::ActionKind::kCheck) {
          u->path = u->path.empty() ? a.token : u->path + "/" + a.token;
          break;
        }
    }
    u->h.record("ua4-browse-root", u->ok, u->verdict(UA4::panels(d)));
    u->h.shot(d->window()->window(), "ua4_3way_root.png");
    if (!u->path.empty()) d->browser().go_to(u->path);
    return true;
  }, 320);
  // Down the line by kind: MID bets, IP folds (one step each, after the last settled).
  for (const auto kind : {gs::api::ActionKind::kBet, gs::api::ActionKind::kFold}) {
    add(kind == gs::api::ActionKind::kBet ? "ua4-browse-bet" : "ua4-browse-fold", [u, kind] {
      Document* d = u->tw;
      if (!u->alive(d) || u->path.empty()) return true;
      if (!u->settled(d, u->path) && u->h.waited() < 300) return false;
      for (const auto& a : d->browser().snapshot()->node().header.actions)
        if (a.kind == kind) {
          u->path += "/" + a.token;
          d->browser().go_to(u->path);
          return true;
        }
      u->h.record("ua4-browse-line", false, "no such action at " + u->path);
      u->path.clear();
      return true;
    }, 320);
  }
  add("ua4-browse-fold-node", [u] {
    Document* d = u->tw;
    if (!u->alive(d) || u->path.empty()) return true;
    if ((!u->settled(d, u->path) || u->h.waited() < 3) && u->h.waited() < 300) return false;
    u->start();
    const auto* s = d->browser().snapshot();
    u->need(u->settled(d, u->path), "at " + u->path);
    if (s) {
      const auto& n = s->node();
      u->need(n.live_seats.size() == 2 && gs::app::three_way_pot(n), "two live seats in a pot of three");
      const auto seats = d->window()->global<ViewsBridge>().get_node_seats();
      const size_t rows = seats ? seats->row_count() : 0;
      u->need(rows == 3, "still three panels (" + std::to_string(rows) + ")");
      if (rows == 3) u->need(std::string(seats->row_data(2)->name).ends_with("(folded)"), "IP marked folded");
      u->heads_up_only_off(d);
    }
    u->h.record("ua4-browse-fold-node", u->ok, u->verdict(u->path + ": " + UA4::panels(d)));
    u->h.shot(d->window()->window(), "ua4_3way_after_fold.png");
    // Review fix: OOP folds as well (a fold terminal with one seat left, as MC14 showed it).
    std::string next;
    if (s)
      for (const auto& a : s->node().header.actions)
        if (a.kind == gs::api::ActionKind::kFold) next = u->path + "/" + a.token;
    if (next.empty()) {
      u->h.record("ua4-browse-fold-fold", false, "no fold at " + u->path);
      u->path.clear();
    } else {
      u->path = next;
      d->browser().go_to(u->path);
    }
    return true;
  }, 320);
  add("ua4-browse-fold-fold", [u] {
    Document* d = u->tw;
    if (!u->alive(d)) return true;
    if (!u->path.empty()) {
      if ((!u->settled(d, u->path) || u->h.waited() < 3) && u->h.waited() < 300) return false;
      u->start();
      const auto* s = d->browser().snapshot();
      u->need(u->settled(d, u->path), "at " + u->path);
      if (s) {
        const auto& n = s->node();
        u->need(n.status.ok(), "the node (" + n.status.message + ")");
        u->need(n.header.kind == gs::api::NodeKind::kTerminalFold && n.live_seats.size() == 1,
                "a fold terminal, one seat left");
        const auto seats = d->window()->global<ViewsBridge>().get_node_seats();
        const size_t rows = seats ? seats->row_count() : 0;
        u->need(rows == 3, "still three panels (" + std::to_string(rows) + ")");
      }
      u->h.record("ua4-browse-fold-fold", u->ok, u->verdict(u->path + ": " + UA4::panels(d)));
      u->h.shot(d->window()->window(), "ua4_3way_fold_fold.png");
    }
    u->close(u->tw);
    if (u->alive(u->h.doc)) u->h.doc->window()->show();
    return true;
  }, 320);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(2100, "ua4", add_ua4_steps);

}  // namespace isolver
