// UA2 (docs/design/unified_app.md §3.5, docs/design/ua2.md): Solve This Flop Exactly in the app core.
// * The helpers: the flop decision of a path, where the command applies, derived_from read back and carried to a
//   suit-isomorphic flop, NodeViews under a suit permutation, root values side by side.
// * AppModel over a real heads-up blueprint (20 bb, one size a street, synthetic buckets; 4 iterations): the command
//   at a flop node opens a linked heads-up window that builds and solves the projection (stub engine here: the
//   gate's), saves itself to the library with provenance.derived_from, links back (path translation both ways),
//   compares root values and nodes across the two solutions; the in-session table finds the closed solve again,
//   a suit-isomorphic flop finds it with its suit map (combos mapped).
// * The real heads-up engine on the same blueprint (at a monotone flop: a smaller projection): the saved
//   file's derived_from, the spot against the projection, a node compared at a translated turn node (same
//   tree); a new session finds the save in the library by spot key, and Solve Further continues the less
//   accurate Full save.
#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>

#include "app/app_model.hpp"
#include "app/browser_model.hpp"
#include "app/cards.hpp"
#include "app/compare_nodes.hpp"
#include "app/exact_solves.hpp"
#include "app/live_seats.hpp"
#include "app/spot_document.hpp"
#include "fixtures.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

int C(const char* s) { return *parse_card(s); }
constexpr size_t N = size_t(api::kNumCombos);

json read_json(const fs::path& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

// Heads-up 20 bb with the HU blueprint example's preflop rules and one bet size a street (the MC10 / MC11 tests'
// spot): the projection's tree stays small.
std::string small_spot() {
  json s = read_json(test::source_path("schemas/examples/v2/hu_100bb_blueprint.ispot"))["spot"];
  for (json& seat : s["seats"]) seat["stack"] = 2000;
  json& e = s["tree"]["postflop"][0]["tree"];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : e["sizes"][st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  e["raise_cap"] = {1, 1, 1};
  return s.dump();
}

const std::string kBlueprintOpts =
    R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":5,)"
    R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
    R"("value_deals":2048,"metric_deals":2048,"showdown":"dealt"})";

// The blueprint file, made once per run (4 deterministic iterations, Standard save).
const fs::path& blueprint_file() {
  static const fs::path f = [] {
    const fs::path dir = fs::temp_directory_path() / "gs_app_ua2_blueprint";
    fs::create_directories(dir);
    const fs::path out = dir / "hu20_bp.isol";
    api::Status st;
    JobRef job(api::job_create("nlhe_mccfr", st), gs_api_job_release);
    if (!job) return fs::path();
    api::EngineOptions eo{"nlhe_mccfr", 2, api::Performance::kBalanced, kBlueprintOpts};
    if (!job->build(small_spot(), eo).ok()) return fs::path();
    api::Progress p = job->progress(0);
    for (int i = 0; i < 3000 && p.state != api::JobState::kReady && p.state != api::JobState::kFailed; ++i)
      p = job->wait_progress(p.seq, 100, 0);
    if (p.state != api::JobState::kReady) return fs::path();
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 4;
    if (!job->go(t).ok()) return fs::path();
    for (int i = 0; i < 3000 && p.state != api::JobState::kFinished && p.state != api::JobState::kFailed; ++i)
      p = job->wait_progress(p.seq, 100, 0);
    if (p.state != api::JobState::kFinished) return fs::path();
    return job->save(out.string(), api::SaveMode::kStandard).status.ok() ? out : fs::path();
  }();
  return f;
}

AppPaths paths_in(const test::TempDir& tmp) {
  AppPaths p = AppPaths::under(tmp / "config");
  p.templates_dir = test::source_path("schemas/examples");
  return p;
}

// Every window ticks; posted answers run.
void tick_all(AppModel& app, ManualPoster& ui) {
  ui.drain();
  for (Workspace* w : app.windows()) w->tick();
  ui.drain();
}
bool until(AppModel& app, ManualPoster& ui, double seconds, const std::function<bool()>& pred) {
  return test::wait_until(seconds, [&] {
    tick_all(app, ui);
    return pred();
  });
}
bool settled(AppModel& app, ManualPoster& ui, Workspace& w) {
  return until(app, ui, 60, [&] { return w.browser().snapshot() && !w.browser().loading(); });
}
bool at(AppModel& app, ManualPoster& ui, Workspace& w, const std::string& path) {
  return until(app, ui, 60, [&] {
    const auto* s = w.browser().snapshot();
    return s && !w.browser().loading() && s->node().header.path == path;
  });
}

// A model on a library of its own, with a short target for the exact solves.
void configure(AppModel& app, const test::TempDir& tmp, double target_pct, uint32_t max_iters,
               api::SaveMode mode = api::SaveMode::kStandard) {
  Settings s = app.settings().current();
  s.files.library_root = (tmp / "library").string();
  s.files.default_save_mode = mode;
  s.solver.accuracy_pct = target_pct;
  s.solver.max_iterations = max_iters;
  s.solver.backend = "cpu";
  app.update_settings(s);
}

Workspace* open_blueprint(AppModel& app, ManualPoster& ui) {
  api::Status err;
  Workspace* w = app.open(blueprint_file(), &err);
  if (!w) return nullptr;
  if (!until(app, ui, 60, [&] { return w->loader().phase() == SolutionLoader::Phase::kOpen; })) return nullptr;
  return settled(app, ui, *w) ? w : nullptr;
}

struct Done {
  bool called = false;
  AppModel::ExactResult r;
  AppModel::ExactDone fn() {
    return [this](const AppModel::ExactResult& x) {
      called = true;
      r = x;
    };
  }
};

}  // namespace

// The helpers without windows.
TEST(app_ua2_helpers) {
  CHECK(flop_decision_of("C/X/DQsJh2h") == std::optional<std::string>("C/X/DQsJh2h"));
  CHECK(flop_decision_of("C/X/DQsJh2h/X/B100/C/D3c") == std::optional<std::string>("C/X/DQsJh2h"));
  CHECK(flop_decision_of("F/F/F/R250/F/C/DQsJh2h/X") == std::optional<std::string>("F/F/F/R250/F/C/DQsJh2h"));
  CHECK(!flop_decision_of("C/X") && !flop_decision_of("-") && !flop_decision_of("") && !flop_decision_of("C/X/D3c"));
  CHECK(!flop_decision_of("C/X/DQsZz2h"));

  api::NodeView n;
  n.header.path = "C/X/DQsJh2h";
  n.header.street = api::Street::kFlop;
  n.header.kind = api::NodeKind::kDecision;
  n.seats = {{0, "BB", "BB"}, {1, "SB", "SB"}};
  n.live_seats = {0, 1};
  CHECK(exact_solve_applies(n));
  api::NodeView pre = n;
  pre.header.street = api::Street::kPreflop;
  pre.header.path = "C";
  CHECK(!exact_solve_applies(pre));
  api::NodeView bad = n;
  bad.status = {api::Code::kNotFound, "x", ""};
  CHECK(!exact_solve_applies(bad));
  api::NodeView fold = n;
  fold.header.kind = api::NodeKind::kTerminalFold;
  fold.header.path = "C/X/DQsJh2h/B100/F";
  fold.live_seats.clear();
  CHECK(exact_solve_applies(fold));
  // 3-way blueprint pots also support Solve This Flop Exactly (including after a fold); 4-way pots do not.
  api::NodeView three = n;
  three.flags.pot_players = 3;
  CHECK(exact_solve_applies(three));
  three.header.kind = api::NodeKind::kTerminalFold;
  three.header.path = "C/X/DQsJh2h/B100/F";
  CHECK(exact_solve_applies(three));
  api::NodeView four = three;
  four.flags.pot_players = 4;
  CHECK(!exact_solve_applies(four));

  // derived_from read back; carried to an isomorphic flop with its map; paths translate through it.
  const json df = {{"kind", "hu_flop_projection"},
                   {"solution_id", "0190a000-0000-7000-8000-000000000001"},
                   {"path", "C/X/DQsJh2h"},
                   {"root", "C/X"},
                   {"board", "QsJh2h"},
                   {"seat_ids", {"BB", "SB"}},
                   {"translation", {{"prefix", "C/X/DQsJh2h"}, {"suit_map", {0, 1, 2, 3}}}}};
  const json prov = {{"engine", "hu_postflop"}, {"derived_from", df}};
  CHECK(derived_from_of(prov.dump()) == df.dump());
  CHECK(derived_from_of("{}").empty() && derived_from_of("nope").empty() && derived_from_of("").empty());
  const auto info = parse_exact_link(df.dump());
  CHECK(info && info->path == "C/X/DQsJh2h" && info->root == "C/X" && info->board == "QsJh2h");
  CHECK(info && info->seat_ids == (std::vector<std::string>{"BB", "SB"}) && is_identity(info->suit_map));
  CHECK(!parse_exact_link("{}") && !parse_exact_link("[]") && !parse_exact_link(""));
  // QdJc2c: s->d, h->c carries... the reverse: the map takes the blueprint flop's suits (d, c) to the solve's (s, h).
  const SuitPerm map{2, 3, 0, 1};  // c->h, d->s, h->c, s->d (an involution here)
  const std::string link = relink(df.dump(), "C/X/DQdJc2c", map);
  const auto li = parse_exact_link(link);
  CHECK(li && li->path == "C/X/DQdJc2c" && li->board == "QdJc2c" && li->suit_map == map);
  CHECK(li && li->solution_id == info->solution_id && li->root == "C/X");
  const api::PathTranslation fwd = api::to_projected_path(link, "C/X/DQdJc2c/X/X/D3c", {});
  CHECK(fwd.status.ok() && fwd.path == "X/X/D3h");
  const api::PathTranslation back = api::to_blueprint_path(link, "X/X/D3h", {});
  CHECK(back.status.ok() && back.path == "C/X/DQdJc2c/X/X/D3c");
  CHECK(relink("nope", "C/X/DQdJc2c", map).empty() && relink(df.dump(), "C/X", map).empty());

  CHECK(suit_perm_of({1, 0, 3, 2}) == std::optional<SuitPerm>(SuitPerm{1, 0, 3, 2}));
  CHECK(!suit_perm_of({0, 0, 1, 2}) && !suit_perm_of({0, 1, 2}) && !suit_perm_of({0, 1, 2, 4}));
  CHECK(inverse_suits(SuitPerm{1, 2, 3, 0}) == (SuitPerm{3, 0, 1, 2}));

  // A NodeView under a permutation: rows move to the permuted combos, the board too; identity is a no-op.
  api::NodeView v;
  v.header.board = {C("Qs"), C("Jh"), C("2h")};
  v.reach.assign(2 * N, 0.f);
  v.present.assign(2 * N, 0);
  v.strategy.assign(2 * N, 0.f);
  v.bucket.assign(N, 0);
  const int aks = combo_index(C("As"), C("Ks")), akd = combo_index(C("Ad"), C("Kd"));
  v.reach[N + size_t(aks)] = 0.75f;
  v.present[N + size_t(aks)] = 1;
  v.strategy[size_t(aks)] = 0.25f;
  v.bucket[size_t(aks)] = 7;
  const api::NodeView p = permute_node_suits(v, map);  // s -> d
  CHECK(p.header.board == (api::I32Vec{C("Qd"), C("Jc"), C("2c")}));
  CHECK(p.reach[N + size_t(akd)] == 0.75f && p.reach[N + size_t(aks)] == 0.f && p.present[N + size_t(akd)] == 1);
  CHECK(p.strategy[size_t(akd)] == 0.25f && p.bucket[size_t(akd)] == 7);
  double total = 0;
  for (float x : p.reach) total += x;
  CHECK(std::abs(total - 0.75) < 1e-9);
  CHECK(permute_node_suits(permute_node_suits(v, map), inverse_suits(map)).reach == v.reach);
  CHECK(permute_node_suits(v, identity_suits()).reach == v.reach);

  // Root values side by side.
  RootValues r;
  CHECK(root_values_text(r, NumberFormat{}).empty());
  api::NodeView b = n;
  b.header.pot = 200;
  b.seat_ev = {80, 120};
  b.seat_equity = {0.4, 0.6};
  b.values_estimated = true;
  set_blueprint_root(r, b);
  CHECK(r.has_blueprint() && !r.has_exact() && r.seats == (std::vector<std::string>{"BB", "SB"}) && r.pot == 200);
  NumberFormat bb;
  bb.units = Units::kBigBlinds;
  bb.big_blind = 100;
  std::string text = root_values_text(r, bb);
  CHECK(text.find("BB 0.8 bb → –") != std::string::npos && text.find("(≈)") != std::string::npos);
  api::NodeView x = n;
  x.header.pot = 200;
  x.seat_ev = {70, 130};
  set_exact_root(r, x);
  text = root_values_text(r, bb);
  CHECK(r.has_exact() && text.find("BB 0.8 bb → 0.7 bb") != std::string::npos && text.find("SB 1.2 bb → 1.3 bb") != std::string::npos);
  CHECK(exact_document_name("QsJh2h", "C/X") == "QsJh2h exact (C/X)");
}

// The command on the stub engine (the gate's): a new linked window solving the projection, its autosave and
// provenance, the link bar, root values, the back link at a translated node, Compare across the solutions; the
// session table after closing, a suit-isomorphic flop, Solve Further from a Standard save, and the back link of a
// closed blueprint by its solution id.
TEST(app_ua2_solve_flop_exactly) {
  const test::SmallOpenValueBudget values;  // the blueprint's values: 16,384 deals a node, no time cap
  CHECK(!blueprint_file().empty());
  if (blueprint_file().empty()) return;
  test::TempDir tmp("ua2_stub");
  ManualPoster ui;
  std::string exact_file;
  std::string exact_key;
  {
    AppModel app(paths_in(tmp), ui.poster(), "hu_postflop_stub");
    app.load();
    configure(app, tmp, 1.0, 2000);  // the stub reaches 1% in about 70 iterations (8 ms each)
    Workspace* bp = open_blueprint(app, ui);
    CHECK(bp != nullptr);
    if (!bp) return;
    BrowserModel& b = bp->browser();
    // Not at a preflop node or the flop root.
    CHECK(!app.link_bar(*bp).visible);
    b.go_to("C/X");
    CHECK(at(app, ui, *bp, "C/X"));
    CHECK(!app.link_bar(*bp).visible);
    Done refused;
    app.solve_flop_exactly(*bp, refused.fn());
    CHECK(refused.called && !refused.r.status.ok() && !refused.r.window);
    // The flop: the bar offers the command, the lookup finds nothing yet.
    b.go_to("C/X/DQsJh2h");
    CHECK(at(app, ui, *bp, "C/X/DQsJh2h"));
    LinkBar bar = app.link_bar(*bp);
    CHECK(bar.visible && bar.buttons.size() == 1 && bar.buttons[0].id == "analysis.solve_exact");
    bool looked = false;
    app.exact_availability(*bp, [&](const AppModel::ExactAvailability& a) {
      looked = true;
      CHECK(a.status.ok() && a.root_path == "C/X/DQsJh2h" && !a.hit && a.spot_key.starts_with("3:"));
    });
    CHECK(until(app, ui, 30, [&] { return looked; }));
    CHECK(app.availability(*bp) && !app.availability(*bp)->hit);
    CHECK(app.link_bar(*bp).text.find("no exact solution yet") != std::string::npos);

    // Solve This Flop Exactly.
    const api::Projection proj = b.source()->project("C/X/DQsJh2h");
    CHECK(proj.status.ok());
    exact_key = proj.spot_key;
    Done d;
    app.solve_flop_exactly(*bp, d.fn());
    CHECK(until(app, ui, 30, [&] { return d.called; }));
    CHECK(d.r.status.ok() && d.r.created && d.r.solving && d.r.window && d.r.path == "-");
    Workspace* ex = d.r.window;
    if (!ex) return;
    CHECK(!ex->preflop() && ex->document().doc().spot_json == proj.spot_json);
    const json opts = json::parse(ex->document().doc().engine->options_json);
    CHECK(opts.contains("derived_from") && opts["derived_from"] == json::parse(proj.derived_from_json));
    CHECK(ex->exact_autosave() && ex->exact_link() && ex->exact_link()->blueprint == bp);
    CHECK(ex->exact_link()->root.has_blueprint());  // the blueprint's flop decision values, taken with the projection
    // It builds, solves to the target and saves itself to the library.
    CHECK(until(app, ui, 60, [&] { return ex->job().state() == api::JobState::kFinished && ex->job().solution_saved(); }));
    const auto& saved = ex->job().last_save();
    CHECK(saved && saved->status.ok() && fs::path(saved->file).parent_path() == tmp / "library" / "Solutions");
    exact_file = saved ? saved->file : "";
    CHECK(derived_from_of(ex->browser().source()->provenance_json()) == json::parse(proj.derived_from_json).dump());
    const api::SolutionProbe probe = api::probe_solution(exact_file);
    CHECK(probe.status.ok() && json::parse(probe.header_json)["provenance"]["derived_from"] ==
                                   json::parse(proj.derived_from_json));
    // While open, the session table answers the blueprint's bar.
    CHECK(app.availability(*bp) && app.availability(*bp)->hit && app.availability(*bp)->hit->window == ex);
    CHECK(app.link_bar(*bp).buttons.size() == 1 && app.link_bar(*bp).text.find("available") != std::string::npos);

    // The exact window's bar and root values side by side.
    bar = app.link_bar(*ex);
    CHECK(bar.visible && bar.text.find("C/X/DQsJh2h") != std::string::npos);
    CHECK(bar.buttons.size() == 2 && bar.buttons[0].id == "analysis.from_blueprint" &&
          bar.buttons[1].id == "analysis.compare_blueprint");
    CHECK(app.exact_root_due(*ex));
    bool rooted = false;
    app.refresh_exact_root(*ex, [&] { rooted = true; });
    CHECK(!app.exact_root_due(*ex));  // one query out at a time
    CHECK(until(app, ui, 30, [&] { return rooted; }));
    const RootValues& rv = ex->exact_link_state()->root;
    CHECK(rv.has_blueprint() && rv.has_exact() && rv.seats == (std::vector<std::string>{"BB", "SB"}));
    CHECK(rv.exact_ev.size() == 2 && std::isfinite(rv.exact_ev[0]) && std::isfinite(rv.exact_ev[1]));
    CHECK(std::abs(rv.blueprint_ev[0] + rv.blueprint_ev[1] - rv.pot) < 0.25 * rv.pot);  // sampled estimates
    CHECK(app.link_bar(*ex).detail.find(" → ") != std::string::npos);
    CHECK(!app.exact_root_due(*ex));

    // The back link at a translated node: check, check, the turn 3c.
    CHECK(settled(app, ui, *ex));
    ex->browser().go_to("X/X/D3c");
    CHECK(at(app, ui, *ex, "X/X/D3c"));
    Done back;
    app.open_blueprint_of(*ex, back.fn());
    CHECK(back.called && back.r.status.ok() && back.r.window == bp && back.r.path == "C/X/DQsJh2h/X/X/D3c");
    CHECK(at(app, ui, *bp, "C/X/DQsJh2h/X/X/D3c"));
    // Compare Nodes across the two solutions at that node.
    bool compared = false;
    AppModel::CrossCompare cc;
    app.compare_with_blueprint(*ex, [&](const AppModel::CrossCompare& c) {
      compared = true;
      cc = c;
    });
    CHECK(until(app, ui, 30, [&] { return compared; }));
    CHECK(cc.status.ok() && cc.before.header.path == "C/X/DQsJh2h/X/X/D3c" && cc.after.header.path == "X/X/D3c");
    CHECK(cc.before.seats.size() == 2 && cc.after.seats.size() == 2 && cc.before.seats[0].id == cc.after.seats[0].id);
    CompareNodesModel cmp;
    cmp.set_nodes(cc.before, cc.after, cc.before_label, cc.after_label);
    CHECK(cmp.valid() && cmp.seat_labels().size() == 2 && cmp.diff_grid().cells.size() == size_t(api::kNumClasses));

    // Closed: the session table keeps the file; the command opens it without solving.
    app.close_window(ex);
    CHECK(app.exact_session().size() == 1 && app.exact_session()[0].file == fs::path(exact_file) &&
          !app.exact_session()[0].window);
    b.go_to("C/X/DQsJh2h/X");
    CHECK(at(app, ui, *bp, "C/X/DQsJh2h/X"));
    Done again;
    app.solve_flop_exactly(*bp, again.fn());
    CHECK(until(app, ui, 30, [&] { return again.called; }));
    CHECK(again.r.status.ok() && again.r.created && !again.r.solving && again.r.path == "X");
    Workspace* ex2 = again.r.window;
    CHECK(ex2 && ex2->browse_mode() && ex2->solution_file() == fs::path(exact_file));
    if (!ex2) return;
    CHECK(until(app, ui, 30, [&] {
      return ex2->loader().phase() == SolutionLoader::Phase::kOpen && ex2->browser().snapshot() && !ex2->browser().loading();
    }));
    CHECK(ex2->browser().path() == "X" && is_identity(ex2->exact_link()->suit_map));

    // A suit-isomorphic flop of the same line: the same solve, its suit map, combos carried to the blueprint's suits.
    b.go_to("C/X/DQdJc2c/X/X/D3d");
    CHECK(at(app, ui, *bp, "C/X/DQdJc2c/X/X/D3d"));
    Done iso;
    app.solve_flop_exactly(*bp, iso.fn());
    CHECK(until(app, ui, 30, [&] { return iso.called; }));
    CHECK(iso.r.status.ok() && iso.r.window == ex2 && !iso.r.created && !iso.r.solving);
    const SuitPerm m = ex2->exact_link()->suit_map;
    CHECK(!is_identity(m));
    CHECK(make_card(card_rank(C("Qd")), m[size_t(card_suit(C("Qd")))]) == C("Qs"));
    CHECK(make_card(card_rank(C("Jc")), m[size_t(card_suit(C("Jc")))]) == C("Jh"));
    CHECK(iso.r.path == "X/X/D3" + std::string(1, suit_char(m[size_t(card_suit(C("3d")))])));
    CHECK(at(app, ui, *ex2, ex2->browser().path()) && ex2->browser().snapshot()->node().status.ok());
    compared = false;
    app.compare_with_blueprint(*ex2, [&](const AppModel::CrossCompare& c) {
      compared = true;
      cc = c;
    });
    CHECK(until(app, ui, 30, [&] { return compared; }));
    CHECK(cc.status.ok() && cc.before.header.path == "C/X/DQdJc2c/X/X/D3d");
    CHECK(cc.after.header.board == cc.before.header.board);  // the exact node in the blueprint's suits
    // Combo for combo: the exact node's reach, carried back, is where the blueprint's own suits put it.
    const api::NodeView& raw = ex2->browser().snapshot()->node();
    // A♠K♦ in the blueprint's suits is the solve's A♦K♠ (the map swaps d and s): another row.
    const int ak = combo_index(C("As"), C("Kd"));
    const int ak_exact = combo_index(make_card(card_rank(C("As")), m[size_t(card_suit(C("As")))]),
                                     make_card(card_rank(C("Kd")), m[size_t(card_suit(C("Kd")))]));
    CHECK(ak != ak_exact);
    CHECK(raw.reach.size() == 2 * N && cc.after.reach.size() == 2 * N);
    if (raw.reach.size() == 2 * N && cc.after.reach.size() == 2 * N) {
      CHECK(raw.reach[size_t(ak_exact)] > 0.f);
      CHECK(cc.after.reach[size_t(ak)] == raw.reach[size_t(ak_exact)]);
      CHECK(cc.after.reach[size_t(ak_exact)] == raw.reach[size_t(ak)]);
    }
    // Back again from the permuted flop's turn: the blueprint's own suits.
    Done back2;
    app.open_blueprint_of(*ex2, back2.fn());
    CHECK(back2.r.status.ok() && back2.r.path == "C/X/DQdJc2c/X/X/D3d");
    // Solve Further from a Standard save (read-only): a new linked window solves the same spot again.
    ex2->exact_link_state()->offer_solve_further = true;  // (the stub's saves carry no exploitability)
    CHECK(app.link_bar(*ex2).buttons.size() == 3 && app.link_bar(*ex2).buttons[2].id == "analysis.solve_further");
    Done f;
    app.solve_further(*ex2, f.fn());
    CHECK(f.called && f.r.status.ok() && f.r.created && f.r.solving && f.r.window && f.r.window != ex2);
    if (f.r.window) {
      CHECK(f.r.window->document().doc().spot_json == ex2->active_spot_json() && f.r.window->exact_autosave());
      CHECK(f.r.window->exact_link() && f.r.window->exact_link()->blueprint == bp);
      CHECK(until(app, ui, 60, [&] { return f.r.window->job().state() == api::JobState::kFinished; }));
      app.close_window(f.r.window);
    }
    CHECK(!ex2->exact_link_state()->offer_solve_further);
    // The blueprint closed: the back link opens it again by its solution id (the session remembers its file).
    app.close_window(bp);
    CHECK(ex2->exact_link() && !ex2->exact_link()->blueprint);
    Done back3;
    app.open_blueprint_of(*ex2, back3.fn());
    CHECK(until(app, ui, 30, [&] { return back3.called; }));
    CHECK(back3.r.status.ok() && back3.r.window && back3.r.created && back3.r.path == "C/X/DQdJc2c/X/X/D3d");
    if (back3.r.window) {
      CHECK(back3.r.window->solution_file() == blueprint_file());
      CHECK(at(app, ui, *back3.r.window, "C/X/DQdJc2c/X/X/D3d"));
      CHECK(ex2->exact_link()->blueprint == back3.r.window);
    }
  }
  // The stub's saves are header-only: the library's index refuses them (no tree section), so the lookup by spot key
  // in a new session is checked with the real engine below.
}

// The real heads-up engine: the saved exact solve carries derived_from, the spot is the projection, the trees match
// node for node at a translated turn node, and a less accurate Full save offers Solve Further, which continues it.
TEST(app_ua2_real_engine) {
  const test::SmallOpenValueBudget values;  // the blueprint's values: 16,384 deals a node, no time cap
  CHECK(!blueprint_file().empty());
  if (blueprint_file().empty()) return;
  test::TempDir tmp("ua2_real");
  std::string exact_file;
  // A monotone flop: with suit isomorphism its projection has half the river boards of Q♠J♥2♥ (675, not
  // 1,429), so the Full save this test writes and reads back is half the size (about 0.5 GB).
  const std::string flop = "C/X/DQsJs2s";
  {
    ManualPoster ui;
    AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
    app.load();
    configure(app, tmp, 0.3, 3, api::SaveMode::kFull);  // three iterations: well above the target
    Workspace* bp = open_blueprint(app, ui);
    CHECK(bp != nullptr);
    if (!bp) return;
    bp->browser().go_to(flop);
    CHECK(at(app, ui, *bp, flop));
    const api::Projection proj = bp->browser().source()->project(flop);
    CHECK(proj.status.ok());
    Done d;
    app.solve_flop_exactly(*bp, d.fn());
    CHECK(until(app, ui, 30, [&] { return d.called; }));
    CHECK(d.r.status.ok() && d.r.solving && d.r.window);
    Workspace* ex = d.r.window;
    if (!ex) return;
    CHECK(ex->engine_id() == "hu_postflop");
    CHECK(until(app, ui, 120, [&] { return ex->job().state() == api::JobState::kFinished && ex->job().solution_saved(); }));
    exact_file = ex->job().last_save() ? ex->job().last_save()->file : "";
    CHECK(ex->job().last_save_mode() == api::SaveMode::kFull);
    const api::SolutionProbe probe = api::probe_solution(exact_file);
    const json h = json::parse(probe.header_json.empty() ? "{}" : probe.header_json);
    CHECK(probe.status.ok() && h["provenance"]["derived_from"] == json::parse(proj.derived_from_json));
    CHECK(h.value("spot_key", "") == proj.spot_key);
    // The solve's spot: the projection's pot, stack and ranges.
    const json s = json::parse(ex->browser().source()->spot_json());
    CHECK(s["start"]["pot"].get<double>() == double(proj.pot));
    CHECK(s["seats"][0]["stack"].get<double>() == double(proj.stack) && s["seats"][1]["stack"].get<double>() == double(proj.stack));
    CHECK(s["seats"][0]["id"] == proj.seat_ids[0] && s["seats"][1]["id"] == proj.seat_ids[1]);
    // Same tree: at a translated turn node both sides have the same actions; Compare by hand class.
    ex->browser().go_to("X/X/D3c");
    CHECK(at(app, ui, *ex, "X/X/D3c"));
    bool compared = false;
    AppModel::CrossCompare cc;
    app.compare_with_blueprint(*ex, [&](const AppModel::CrossCompare& c) {
      compared = true;
      cc = c;
    });
    CHECK(until(app, ui, 60, [&] { return compared; }));
    CHECK(cc.status.ok() && cc.before.header.actions.size() == cc.after.header.actions.size());
    for (size_t a = 0; a < std::min(cc.before.header.actions.size(), cc.after.header.actions.size()); ++a)
      CHECK(cc.before.header.actions[a].token == cc.after.header.actions[a].token);
    CompareNodesModel cmp;
    cmp.set_nodes(cc.before, cc.after, cc.before_label, cc.after_label);
    cmp.set_mode(CompareMode::kStrategyDiff);
    const GridModel g = cmp.diff_grid();
    int in_range = 0;
    for (const auto& c : g.cells) in_range += c.state == CellState::kInRange;
    CHECK(cmp.valid() && in_range > 20);
    // Root values: both halves.
    bool rooted = false;
    app.refresh_exact_root(*ex, [&] { rooted = true; });
    CHECK(until(app, ui, 60, [&] { return rooted; }));
    CHECK(ex->exact_link_state()->root.has_exact() && ex->exact_link_state()->root.has_blueprint());
    app.close_window(ex);
    app.close_window(bp);
  }
  // A new session: the library's save is less accurate than the target; Solve Further continues the Full save.
  {
    ManualPoster ui;
    AppModel app(paths_in(tmp), ui.poster(), "hu_postflop");
    app.load();
    // The continued solve saves itself again in the default save mode: Standard here (tens of MB, not another
    // Full save of 0.5 GB that nothing reads).
    configure(app, tmp, 0.3, 3, api::SaveMode::kStandard);
    Workspace* bp = open_blueprint(app, ui);
    CHECK(bp != nullptr);
    if (!bp) return;
    bp->browser().go_to(flop);
    CHECK(at(app, ui, *bp, flop));
    Done d;
    app.solve_flop_exactly(*bp, d.fn());
    CHECK(until(app, ui, 30, [&] { return d.called; }));
    CHECK(d.r.status.ok() && !d.r.solving && d.r.window);
    Workspace* ex = d.r.window;
    if (!ex) return;
    CHECK(ex->exact_link() && ex->exact_link()->offer_solve_further && ex->exact_link()->hit_exploitability_pct);
    CHECK(until(app, ui, 60, [&] { return ex->can_continue_solution(); }));
    LinkBar bar = app.link_bar(*ex);
    CHECK(bar.buttons.size() == 3 && bar.detail.find("Saved solve at") != std::string::npos);
    Done f;
    app.solve_further(*ex, f.fn());
    CHECK(f.r.status.ok() && f.r.window == ex && f.r.solving && !f.r.created);
    CHECK(until(app, ui, 120, [&] { return ex->job().state() == api::JobState::kFinished && ex->job().solution_saved(); }));
    CHECK(ex->job().progress().iteration > 3);  // continued from the saved iteration
    CHECK(app.link_bar(*ex).detail.find("Saved solve at") == std::string::npos);
    app.close_window(ex);
    app.close_window(bp);
  }
}
