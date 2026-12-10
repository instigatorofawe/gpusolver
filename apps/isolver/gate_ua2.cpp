// UA2: the gate's Solve This Flop Exactly checks (iSolver --gate; docs/design/ua2.md, unified_app.md §3.5). A heads-up
// blueprint (20 bb, one size a street, synthetic buckets; made in-process with the real engine) opens preflop; at the
// Q♠J♥2♥ flop of the limped pot the link bar offers Solve This Flop Exactly, a pointer click opens a linked heads-up
// window that builds, solves (the gate's stub engine) and saves itself to the library; its bar shows the root values
// side by side; From Blueprint (a click) brings the blueprint to the translated turn node; Compare with Blueprint…
// opens Compare Nodes across the two solutions. Closed, the solve is found again from the blueprint (no new solve),
// also from the suit-isomorphic flop Q♦J♣2♣ with its suit map.
#include <atomic>
#include <memory>
#include <nlohmann/json.hpp>
#include <thread>

#include "app.hpp"
#include "app/cards.hpp"
#include "compare_nodes_controller.hpp"
#include "document.hpp"
#include "gate_mc7.hpp"

namespace isolver {

namespace {

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{x - 3, y - 3}));
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

struct UA2 {
  GateHooks h;
  std::filesystem::path bp_file;
  struct Made {  // shared with the maker thread
    std::atomic<bool> done{false};
    std::string error;
  };
  std::shared_ptr<Made> made = std::make_shared<Made>();
  std::thread maker;
  std::string make_error;
  Document* bp = nullptr;  // the blueprint's window
  Document* ex = nullptr;  // the exact solve's window
  std::filesystem::path exact_file;
  bool ok = true;
  std::string why;
  ~UA2() {
    if (maker.joinable()) maker.detach();  // it only touches `made`
  }

  bool alive(const Document* d) const {
    if (!d) return false;
    for (auto* x : h.app->documents())
      if (x == d) return true;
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
  bool at(Document* d, const std::string& path) {
    if (!alive(d)) return false;
    const auto* s = d->browser().snapshot();
    return !d->browser().loading() && s && s->node().header.path == path;
  }
  // Clicks the link bar's button of `id` at its reported rectangle (one rendered frame first); false when the bar
  // has not drawn it yet.
  bool click_link(Document* d, const std::string& id) {
    if (!alive(d)) return false;
    h.grab(d->window()->window(), 991);
    const auto g = d->link_button_geometry(id);
    if (!g) return false;
    click(d->window()->window(), g->x + g->width / 2, g->y + g->height / 2);
    return true;
  }
  // The bar on screen is the model's current one. Document::sync_link_bar runs once per tick, so the shown
  // bar can lag a lookup (or a root-value query) that has just finished: a step that checks the bar waits.
  bool bar_current(Document* d) const {
    if (!alive(d) || !d->workspace()) return false;
    const gs::app::LinkBar m = h.app->model().link_bar(*d->workspace());
    const gs::app::LinkBar& b = d->link_bar();
    if (m.visible != b.visible || m.text != b.text || m.detail != b.detail ||
        m.buttons.size() != b.buttons.size())
      return false;
    for (size_t i = 0; i < m.buttons.size(); ++i)
      if (m.buttons[i].id != b.buttons[i].id || m.buttons[i].title != b.buttons[i].title) return false;
    return true;
  }
  // The document of an exact solve other than `not_this` (the newest).
  Document* exact_doc(const Document* not_this = nullptr) {
    Document* found = nullptr;
    for (auto* d : h.app->documents())
      if (d != not_this && d->workspace() && d->workspace()->exact_link()) found = d;
    return found;
  }
};

}  // namespace

void add_ua2_steps(const GateHooks& hooks) {
  auto u = std::make_shared<UA2>();
  u->h = hooks;
  const GateHooks& h = u->h;
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };
  const std::string flop = "C/X/DQsJh2h";   // limped pot: BB (OOP) first on Q♠J♥2♥
  const std::string iso = "C/X/DQdJc2c";    // the same flop up to suits

  add("ua2-make", [u] {
    if (!u->maker.joinable() && !u->made->done) {
      const std::filesystem::path src(GPUSOLVER_SOURCE_DIR);
      const std::string tables = (src / "tests" / "data" / "equity").string();
      u->bp_file = u->h.docs / "ua2_hu20_blueprint.isol";
      u->maker = std::thread([made = u->made, out = u->bp_file, src, tables] {
        const nlohmann::json opts = {{"tables_dir", tables},
                                     {"traversals_per_iteration", 2048},
                                     {"abstraction", {{"fingerprint", "synthetic:mod:8,8,8"}}},
                                     {"buckets", {{"flop", 8}, {"turn", 8}, {"river", 8}}}};
        made->error = make_gate_solution(src / "schemas/examples/v2/hu_100bb_blueprint.ispot", opts, out,
                                         [](nlohmann::json& s) {
                                           for (nlohmann::json& seat : s["seats"]) seat["stack"] = 2000;
                                           nlohmann::json& t = s["tree"]["postflop"][0]["tree"];
                                           for (const char* st : {"flop", "turn", "river"})
                                             for (nlohmann::json& r : t["sizes"][st]) {
                                               r["bet"] = std::string(st) == "flop" ? "50" : "75";
                                               r["raise"] = "3x";
                                             }
                                           t["raise_cap"] = {1, 1, 1};
                                         });
        made->done = true;
      });
    }
    if (!u->made->done) return false;
    if (u->maker.joinable()) u->maker.join();
    u->make_error = u->made->error;
    u->h.record("ua2-make", u->make_error.empty(),
                u->make_error.empty() ? "HU 20bb blueprint saved (" + u->bp_file.filename().string() + ")"
                                      : u->make_error);
    return true;
  }, 3000);
  add("ua2-open", [u, flop] {
    if (!u->make_error.empty()) {
      u->h.record("ua2-open", false, "no blueprint (see ua2-make)");
      return true;
    }
    u->h.clear_events();
    u->bp = u->h.app->open_path(u->bp_file);
    if (!u->bp) {
      u->h.record("ua2-open", false, "File ▸ Open made no window");
      return true;
    }
    u->bp->window()->window().set_size(slint::LogicalSize({1280.0f, 840.0f}));
    u->h.record("ua2-open", true, "opened " + u->bp_file.filename().string());
    return true;
  });
  add("ua2-go-flop", [u, flop] {
    if (!u->alive(u->bp)) return true;
    const auto ph = u->bp->workspace()->loader().phase();
    if (ph == gs::app::SolutionLoader::Phase::kFailed) {
      u->h.record("ua2-go-flop", false, "the open failed: " + u->bp->workspace()->loader().error().message);
      return true;
    }
    if (ph != gs::app::SolutionLoader::Phase::kOpen || !u->bp->browser().snapshot() || u->bp->browser().loading())
      return false;
    u->bp->browser().go_to(flop);
    return true;
  }, 600);
  // The blueprint's flop: the bar offers the command (the lookup found no solve yet); a click runs it.
  add("ua2-blueprint-bar", [u, flop] {
    if (!u->alive(u->bp)) {
      u->h.record("ua2-blueprint-bar", false, "no blueprint window");
      return true;
    }
    if (!u->at(u->bp, flop) || u->h.waited() < 2) return false;
    const gs::app::LinkBar& b = u->bp->link_bar();
    const auto a = u->h.app->model().availability(*u->bp->workspace());
    // The lookup's answer, then the bar synced from it (a tick later): wait for both.
    if (!a || !u->bar_current(u->bp) || !b.visible || !u->bp->link_button_geometry("analysis.solve_exact")) {
      if (u->h.waited() < 200) {
        u->h.grab(u->bp->window()->window(), 991);
        return false;
      }
    }
    u->start();
    u->need(b.visible, "the link bar shows");
    u->need(a && a->status.ok() && !a->hit, "the lookup ran and found nothing");
    u->need(b.text.find("no exact solution yet") != std::string::npos, "its text (" + b.text + ")");
    u->need(b.buttons.size() == 1 && b.buttons[0].id == "analysis.solve_exact", "one button: Solve This Flop Exactly");
    u->need(u->bp->menus().enabled("analysis.solve_exact"), "Analysis ▸ Solve This Flop Exactly enabled");
    u->h.record("ua2-blueprint-bar", u->ok, u->verdict(b.text));
    u->h.shot(u->bp->window()->window(), "ua2_blueprint_flop.png");
    u->h.clear_events();
    if (!u->click_link(u->bp, "analysis.solve_exact")) {
      u->h.info("ua2-blueprint-bar", "the button is not on screen: the menu command instead");
      u->bp->command("analysis.solve_exact");
    }
    return true;
  }, 300);
  // A new heads-up window: the projection, linked to the blueprint; it builds, solves and saves itself.
  add("ua2-exact-window", [u] {
    if (!u->alive(u->bp)) return true;
    if (!u->h.saw_prefix("exact:")) {
      if (u->h.saw_prefix("exact-failed:") || u->h.waited() > 300) {
        u->h.record("ua2-exact-window", false, "no exact window opened");
        return true;
      }
      return false;
    }
    u->ex = u->exact_doc();
    u->start();
    u->need(u->h.saw("exact-command:analysis.solve_exact"), "the click ran the command");
    u->need(u->ex && u->ex != u->bp, "a new window");
    if (u->ex) {
      auto& w = *u->ex->workspace();
      u->need(!w.preflop() && w.exact_autosave(), "a heads-up postflop window that saves itself");
      u->need(w.exact_link() && w.exact_link()->blueprint == u->bp->workspace(), "linked to the blueprint");
    }
    u->h.record("ua2-exact-window", u->ok,
                u->verdict(u->ex ? u->ex->workspace()->window_title() + " (" + u->ex->workspace()->engine_id() + ")" : "-"));
    return true;
  }, 400);
  add("ua2-exact-solved", [u] {
    if (!u->alive(u->ex)) return true;
    auto& w = *u->ex->workspace();
    const bool done = w.job().state() == gs::api::JobState::kFinished && w.job().solution_saved();
    if (!done) {
      if (w.job().state() == gs::api::JobState::kFailed) {
        u->h.record("ua2-exact-solved", false, "the solve failed: " + w.job().progress().error.message);
        return true;
      }
      return false;
    }
    if (u->h.waited() < 3) return false;
    const auto& s = w.job().last_save();
    u->exact_file = s ? std::filesystem::path(s->file) : std::filesystem::path();
    const auto probe = gs::api::probe_solution(u->exact_file.string());
    const auto hdr = nlohmann::json::parse(probe.header_json.empty() ? "{}" : probe.header_json, nullptr, false);
    u->start();
    u->need(!u->exact_file.empty() && u->exact_file.parent_path().filename() == "Solutions", "saved to the library");
    u->need(hdr.is_object() && hdr.contains("provenance") && hdr["provenance"].contains("derived_from") &&
                hdr["provenance"]["derived_from"].value("path", "") == "C/X/DQsJh2h",
            "provenance.derived_from names the blueprint node");
    u->h.record("ua2-exact-solved", u->ok,
                u->verdict("it " + std::to_string(w.job().progress().iteration) + ", saved " +
                           u->exact_file.filename().string()));
    return true;
  }, 1200);
  // Its bar: where it came from, the root values side by side, the links back.
  add("ua2-exact-bar", [u] {
    if (!u->alive(u->ex)) return true;
    const gs::app::LinkBar& b = u->ex->link_bar();
    const gs::app::ExactLink* l = u->ex->workspace()->exact_link_state();
    const bool ready = l && l->root.has_exact() && l->root.has_blueprint() && u->bar_current(u->ex) &&
                       b.detail.find("→") != std::string::npos &&
                       u->ex->link_button_geometry("analysis.from_blueprint") &&
                       u->ex->browser().snapshot() && !u->ex->browser().loading();
    if (!ready && u->h.waited() < 300) {
      u->h.grab(u->ex->window()->window(), 991);
      return false;
    }
    u->start();
    u->need(b.visible && b.text.find("C/X/DQsJh2h") != std::string::npos, "names the blueprint node (" + b.text + ")");
    u->need(l && l->root.has_exact() && l->root.has_blueprint(), "both root values");
    u->need(b.detail.find("→") != std::string::npos, "blueprint → exact (" + b.detail + ")");
    u->need(b.buttons.size() >= 2 && b.buttons[0].id == "analysis.from_blueprint" &&
                b.buttons[1].id == "analysis.compare_blueprint",
            "From Blueprint and Compare with Blueprint…");
    u->h.record("ua2-exact-bar", u->ok, u->verdict(b.detail));
    u->h.shot(u->ex->window()->window(), "ua2_exact_window.png");
    u->ex->browser().go_to("X/X/D3c");
    return true;
  }, 400);
  // From Blueprint, clicked at the turn: the blueprint at the translated node.
  add("ua2-back-link", [u, flop] {
    if (!u->alive(u->ex) || !u->alive(u->bp)) return true;
    if (u->h.waited() < 2) return false;
    if (!u->at(u->ex, "X/X/D3c")) {
      if (u->h.waited() > 300) {
        u->h.record("ua2-back-link", false, "the exact window did not reach X/X/D3c");
        return true;
      }
      return false;
    }
    if (u->h.waited() == 3 || (u->h.waited() > 3 && u->h.waited() % 50 == 0 && !u->h.saw("exact-command:analysis.from_blueprint"))) {
      u->h.clear_events();
      if (!u->click_link(u->ex, "analysis.from_blueprint")) u->ex->command("analysis.from_blueprint");
      return false;
    }
    if (u->h.waited() < 3) return false;
    const std::string target = flop + "/X/X/D3c";
    if (!u->at(u->bp, target) && u->h.waited() < 300) return false;
    u->start();
    u->need(u->h.saw("exact-command:analysis.from_blueprint"), "the click ran From Blueprint");
    u->need(u->at(u->bp, target), "the blueprint at " + target + " (" + u->bp->browser().path() + ")");
    u->h.record("ua2-back-link", u->ok, u->verdict("X/X/D3c -> " + u->bp->browser().path()));
    u->h.shot(u->bp->window()->window(), "ua2_blueprint_turn.png");
    u->h.clear_events();
    u->ex->command("analysis.compare_blueprint");
    return true;
  }, 600);
  // Compare Nodes: the blueprint's turn node (Before) against the exact solve's (After).
  add("ua2-compare", [u, flop] {
    if (!u->alive(u->ex)) return true;
    CompareNodesController* c = u->ex->compare_nodes();
    if (!c || !c->is_open() || c->busy() || u->h.waited() < 3) {
      if (u->h.waited() < 300) return false;
    }
    u->start();
    u->need(u->h.saw_prefix("compare-blueprint:"), "Compare with Blueprint… ran");
    u->need(u->h.saw("compare-blueprint:" + flop + "/X/X/D3c|X/X/D3c"), "the two nodes");
    u->need(c && c->is_open() && c->model().valid(), "Compare Nodes open");
    u->h.record("ua2-compare", u->ok, u->verdict(c && c->model().valid() ? "Blueprint vs Exact" : "-"));
    if (c && c->window()) u->h.shot(c->window()->window(), "ua2_compare.png");
    if (c) c->close();
    return true;
  }, 400);
  // Closed (saved), then the command again from the blueprint: the same solve opens, nothing is solved again.
  add("ua2-close-exact", [u, iso] {
    if (!u->alive(u->ex)) return true;
    if (u->h.waited() == 0) u->ex->command("file.close");
    if (auto* c = u->h.app->confirm_dialog(); c && (*c)->window().is_visible()) {
      u->h.record("ua2-close-exact", false, "closing the saved exact solve asked a question");
      u->h.app->answer_confirm(DialogChoice::kDestructive);
      return false;
    }
    if (u->alive(u->ex)) return false;
    u->ex = nullptr;
    if (u->alive(u->bp)) u->bp->browser().go_to(iso);
    return true;
  }, 120);
  add("ua2-reopen", [u, iso] {
    if (!u->alive(u->bp)) return true;
    if (!u->at(u->bp, iso) || u->h.waited() < 2) return false;
    const auto a = u->h.app->model().availability(*u->bp->workspace());
    // The bar is synced from the model once per tick, so it can lag the availability by a tick: wait for both.
    if ((!a || !a->hit || !u->bar_current(u->bp) || !u->bp->link_button_geometry("analysis.solve_exact")) &&
        u->h.waited() < 200) {
      u->h.grab(u->bp->window()->window(), 991);
      return false;
    }
    u->start();
    const gs::app::LinkBar& b = u->bp->link_bar();
    u->need(a && a->hit && a->hit->file == u->exact_file, "the session's solve found for the isomorphic flop");
    u->need(b.text.find("Exact solution available") != std::string::npos, "the bar says so (" + b.text + ")");
    u->need(b.buttons.size() == 1 && b.buttons[0].title == "Open Exact Solution", "Open Exact Solution");
    u->need(u->bp->menus().title("analysis.solve_exact") == "Open Exact Solution", "the menu item too");
    u->h.record("ua2-reopen", u->ok, u->verdict(b.text));
    u->h.shot(u->bp->window()->window(), "ua2_blueprint_available.png");
    u->h.clear_events();
    if (!u->click_link(u->bp, "analysis.solve_exact")) u->bp->command("analysis.solve_exact");
    return true;
  }, 300);
  add("ua2-reopened", [u] {
    if (!u->alive(u->bp)) return true;
    if (!u->h.saw_prefix("exact:")) {
      if (u->h.saw_prefix("exact-failed:") || u->h.waited() > 300) {
        u->h.record("ua2-reopened", false, "no window for the saved solve");
        return true;
      }
      return false;
    }
    Document* d = u->exact_doc(u->bp);
    if (!d || d->workspace()->loader().phase() != gs::app::SolutionLoader::Phase::kOpen || !d->browser().snapshot() ||
        d->browser().loading() || u->h.waited() < 3)
      return u->h.waited() > 400;
    u->ex = d;
    auto& w = *d->workspace();
    const auto m = w.exact_link()->suit_map;
    u->start();
    u->need(w.browse_mode() && w.solution_file() == u->exact_file, "the saved file, read-only (no new solve)");
    u->need(!gs::app::is_identity(m), "a suit map to the isomorphic flop");
    u->need(d->browser().path() == "-", "at its root (" + d->browser().path() + ")");
    std::string ms;
    for (int s = 0; s < 4; ++s) ms += std::string(1, "cdhs"[s]) + "->" + "cdhs"[m[size_t(s)]] + " ";
    u->h.record("ua2-reopened", u->ok, u->verdict(w.window_title() + ", suits " + ms));
    u->h.shot(d->window()->window(), "ua2_exact_reopened.png");
    return true;
  }, 600);
  // Done: both windows close (the blueprint asks nothing: it is read-only).
  for (const char* which : {"exact", "blueprint"}) {
    add(std::string("ua2-close-") + which + "-end", [u, which] {
      Document*& d = std::string(which) == "exact" ? u->ex : u->bp;
      if (!u->alive(d)) {
        d = nullptr;
        return true;
      }
      if (u->h.waited() == 0) d->command("file.close");
      if (auto* c = u->h.app->confirm_dialog(); c && (*c)->window().is_visible()) {
        u->h.app->answer_confirm(DialogChoice::kDestructive);
        return false;
      }
      if (u->alive(d)) return false;
      d = nullptr;
      if (u->h.doc) u->h.doc->window()->show();
      return true;
    }, 120);
  }
  add("ua2-settle", [u] { return u->h.waited() >= 3; });
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(1800, "ua2", add_ua2_steps);

}  // namespace isolver
