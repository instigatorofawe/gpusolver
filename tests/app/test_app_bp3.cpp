// Linked 3-way flop solve in the app core:
// * Helpers: exact_solve_applies on 3-way blueprint flop/turn/river/fold/showdown nodes vs standalone 3-way and 4-way;
//   three_seat_pot_view slicing a 6-seat blueprint's 3-way pot into [OOP, MID, IP]; ExactLinkInfo::is_three_way and
//   relink; 3-seat RootValues and root_values_text; 3-seat permute_node_suits.
// * End-to-end AppModel flow over a 3-handed blueprint: link_bar states, Solve This Flop Exactly routing to
//   mw3_postflop with provenance.derived_from, autosave to the library, 3-seat root EVs, From Blueprint, Compare with
//   Blueprint (3 seats aligned), session cache hit, suit-isomorphic flop relinking, library Store lookup in a fresh
//   session, and Solve Further from a Standard mw3 save.
#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <vector>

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

json read_json(const std::string& rel) {
  std::ifstream f(test::source_path(rel));
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

// A 6-seat blueprint node inside a 3-way pot (BB, CO, BTN at indices 1, 3, 5).
api::NodeView six_seat_3way_node(bool after_fold, const std::string& path = "F/F/R250/F/F/C/DQsJh2h",
                                 api::Street street = api::Street::kFlop,
                                 api::NodeKind kind = api::NodeKind::kDecision) {
  api::NodeView v;
  const char* names[] = {"UTG", "BB", "HJ", "CO", "SB", "BTN"};
  for (int s = 0; s < 6; ++s) v.seats.push_back({s, names[s], names[s]});
  v.pot_seats = {1, 3, 5};
  v.live_seats = after_fold ? api::I32Vec{1, 5} : api::I32Vec{1, 3, 5};
  v.flags.pot_players = 3;
  v.flags.abstracted = true;
  v.values_estimated = true;
  v.header.path = path;
  v.header.kind = kind;
  v.header.street = street;
  v.header.actor = kind == api::NodeKind::kDecision ? 3 : -1;
  v.header.pot = 900;
  v.header.stacks = {10000, 9700, 10000, 9600, 9950, 9500};
  v.header.committed = {0, 300, 0, 300, 0, 300};
  if (kind == api::NodeKind::kDecision) {
    api::Action x, b;
    x.kind = api::ActionKind::kCheck;
    x.seat = 3;
    x.label = x.token = "X";
    b.kind = api::ActionKind::kBet;
    b.seat = 3;
    b.label = "Bet 450";
    b.token = "B450";
    v.header.actions = {x, b};
  }
  v.present.assign(6 * N, 0);
  v.reach.assign(6 * N, 0.f);
  v.ev.assign(6 * N, 0.f);
  v.ev_se.assign(6 * N, 0.f);
  v.equity.assign(6 * N, 0.f);
  v.eqr.assign(6 * N, 0.f);
  v.matchups.assign(6 * N, 0.f);
  const int aks = combo_index(C("As"), C("Ks"));
  v.present[1 * N + size_t(aks)] = 1;
  v.present[3 * N + size_t(aks)] = 1;
  v.present[5 * N + size_t(aks)] = 1;
  v.reach[1 * N + size_t(aks)] = 0.25f;
  v.reach[3 * N + size_t(aks)] = 0.50f;
  v.reach[5 * N + size_t(aks)] = 0.75f;
  v.ev[1 * N + size_t(aks)] = 110.f;
  v.ev[3 * N + size_t(aks)] = 220.f;
  v.ev[5 * N + size_t(aks)] = 330.f;
  v.ev_se[3 * N + size_t(aks)] = 12.f;
  v.equity[1 * N + size_t(aks)] = 0.2f;
  v.equity[3 * N + size_t(aks)] = 0.3f;
  v.equity[5 * N + size_t(aks)] = 0.5f;
  v.eqr[5 * N + size_t(aks)] = 1.1f;
  v.matchups[1 * N + size_t(aks)] = 10.f;
  v.matchups[3 * N + size_t(aks)] = 20.f;
  v.matchups[5 * N + size_t(aks)] = 30.f;
  v.seat_combos = {0, 210, 0, 180, 0, 240};
  v.seat_ev = {0, 250, 0, 300, 0, 350};
  v.seat_equity = {0, 0.28, 0, 0.32, 0, 0.40};
  v.seat_eqr = {0, 0.99, 0, 1.04, 0, 0.97};
  return v;
}

AppPaths paths_in(const test::TempDir& tmp) {
  AppPaths p = AppPaths::under(tmp / "config");
  p.templates_dir = test::source_path("schemas/examples");
  return p;
}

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

void configure(AppModel& app, const test::TempDir& tmp, double target_pct, uint32_t max_iters) {
  Settings s = app.settings().current();
  s.files.library_root = (tmp / "library").string();
  s.files.default_save_mode = api::SaveMode::kStandard;
  s.solver.accuracy_pct = target_pct;
  s.solver.max_iterations = max_iters;
  s.solver.backend = "cpu";
  app.update_settings(s);
}

std::string child_by_kind(api::Solution& s, const std::string& path, api::ActionKind kind) {
  api::NodeQuery q;
  q.path = path;
  q.fields = 0;
  const api::NavResult r = s.navigate(q);
  if (!r.status.ok()) return {};
  for (const auto& a : r.node.header.actions)
    if (a.kind == kind) return path.empty() || path == "-" ? a.token : path + "/" + a.token;
  return {};
}

// Small 3-handed 10bb blueprint with a tiny all-in-only 3-way postflop tree so mw3_postflop solves quickly.
std::string small_3handed_blueprint_spot() {
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  s["seats"] = json::array({{{"id", "SB"}, {"stack", 1000}},
                            {{"id", "BB"}, {"stack", 1000}},
                            {{"id", "BTN"}, {"stack", 1000}}});
  s["start"] = {{"street", "preflop"}};
  json hu = read_json("schemas/examples/v2/hu_100bb_blueprint.ispot")["spot"]["tree"]["postflop"][0];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : hu["tree"]["sizes"][st]) {
      r["bet"] = "50";
      r["raise"] = "a";
    }
  hu["tree"]["raise_cap"] = {1, 1, 1};
  hu["when"]["players"] = 2;
  json t3 = {{"kind", "sizes"}, {"syntax", "engine"}, {"raise_cap", {1, 1, 1}}};
  for (const char* st : {"flop", "turn", "river"})
    t3["sizes"][st] = {{{"role", "OOP"}, {"bet", "a"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "a"}, {"raise", "a"}}};
  s["tree"] = {{"kind", "rules"},
               {"max_postflop_players", 3},
               {"preflop", read_json("schemas/examples/v2/6max_100bb.ispot")["spot"]["tree"]["preflop"]},
               {"postflop", json::array({hu, {{"when", {{"players", 3}}}, {"tree", t3}}})}};
  return s.dump();
}

const fs::path& three_handed_blueprint_file() {
  static const fs::path f = [] {
    const fs::path dir = fs::temp_directory_path() / "gs_app_bp3_blueprint";
    fs::create_directories(dir);
    const fs::path out = dir / "bp3_10bb.isol";
    const std::string opts =
        R"({"mode":"deterministic","traversals_per_iteration":1024,"batch":128,"seed":7,)"
        R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
        R"("value_deals":1024,"metric_deals":1024,"showdown":"dealt"})";
    api::Status st;
    JobRef job(api::job_create("nlhe_mccfr", st), gs_api_job_release);
    if (!job) return fs::path();
    api::EngineOptions eo{"nlhe_mccfr", 2, api::Performance::kBalanced, opts};
    if (!job->build(small_3handed_blueprint_spot(), eo).ok()) return fs::path();
    api::Progress p = job->progress(0);
    for (int i = 0; i < 3000 && p.state != api::JobState::kReady && p.state != api::JobState::kFailed; ++i)
      p = job->wait_progress(p.seq, 100, 0);
    if (p.state != api::JobState::kReady) return fs::path();
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 2;
    if (!job->go(t).ok()) return fs::path();
    for (int i = 0; i < 3000 && p.state != api::JobState::kFinished && p.state != api::JobState::kFailed; ++i)
      p = job->wait_progress(p.seq, 100, 0);
    if (p.state != api::JobState::kFinished) return fs::path();
    return job->save(out.string(), api::SaveMode::kStandard).status.ok() ? out : fs::path();
  }();
  return f;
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

TEST(app_bp3_exact_solve_applies_and_pot_view) {
  // Blueprint 3-way flop, turn, river, post-fold (2 live), fold terminal (1 live), and showdown terminal all apply.
  const api::NodeView flop = six_seat_3way_node(false);
  CHECK(exact_solve_applies(flop));
  const api::NodeView turn = six_seat_3way_node(false, "F/F/R250/F/F/C/DQsJh2h/X/X/X/D3c", api::Street::kTurn);
  CHECK(exact_solve_applies(turn));
  const api::NodeView river =
      six_seat_3way_node(false, "F/F/R250/F/F/C/DQsJh2h/X/X/X/D3c/X/X/X/D9d", api::Street::kRiver);
  CHECK(exact_solve_applies(river));
  const api::NodeView after_fold = six_seat_3way_node(true, "F/F/R250/F/F/C/DQsJh2h/X/B450/F");
  CHECK(exact_solve_applies(after_fold));
  api::NodeView fold_term =
      six_seat_3way_node(true, "F/F/R250/F/F/C/DQsJh2h/X/B450/F/F", api::Street::kFlop, api::NodeKind::kTerminalFold);
  fold_term.live_seats = {3};
  CHECK(exact_solve_applies(fold_term));
  const api::NodeView sd_term = six_seat_3way_node(false, "F/F/R250/F/F/C/DQsJh2h/X/X/X/D3c/X/X/X/D9d/X/X/X",
                                                   api::Street::kRiver, api::NodeKind::kTerminalShowdown);
  CHECK(exact_solve_applies(sd_term));

  // Preflop, flop root, standalone 3-way solves (no /D<flop> step), and 4-way pots do not apply.
  api::NodeView pre = flop;
  pre.header.street = api::Street::kPreflop;
  pre.header.path = "F/F/R250/F/F/C";
  CHECK(!exact_solve_applies(pre));
  api::NodeView standalone = flop;
  standalone.seats.resize(3);
  standalone.pot_seats = {0, 1, 2};
  standalone.live_seats = {0, 1, 2};
  standalone.header.path = "-";
  CHECK(!exact_solve_applies(standalone));
  standalone.header.path = "X/B450";
  CHECK(!exact_solve_applies(standalone));
  api::NodeView four = flop;
  four.flags.pot_players = 4;
  CHECK(!exact_solve_applies(four));

  // three_seat_pot_view slices a 6-seat 3-way pot to [OOP, MID, IP] at indices {0, 1, 2}.
  const api::NodeView s3 = three_seat_pot_view(flop);
  const int aks = combo_index(C("As"), C("Ks"));
  CHECK_EQ(s3.seats.size(), size_t(3));
  CHECK(s3.seats[0].id == "BB" && s3.seats[1].id == "CO" && s3.seats[2].id == "BTN");
  CHECK(s3.seats[0].index == 1 && s3.seats[1].index == 3 && s3.seats[2].index == 5);
  CHECK(s3.pot_seats == (api::I32Vec{0, 1, 2}));
  CHECK(s3.live_seats == (api::I32Vec{0, 1, 2}));
  CHECK(s3.header.actor == 1);
  CHECK(s3.header.actions.size() == 2 && s3.header.actions[0].seat == 1 && s3.header.actions[1].seat == 1);
  CHECK(s3.header.stacks == (api::I64Vec{9700, 9600, 9500}));
  CHECK(s3.header.committed == (api::I64Vec{300, 300, 300}));
  CHECK(s3.seat_combos == (api::DoubleVec{210, 180, 240}));
  CHECK(s3.seat_ev == (api::DoubleVec{250, 300, 350}));
  CHECK(s3.seat_equity == (api::DoubleVec{0.28, 0.32, 0.40}));
  CHECK(s3.seat_eqr == (api::DoubleVec{0.99, 1.04, 0.97}));
  CHECK_EQ(s3.reach.size(), 3 * N);
  CHECK_EQ(s3.present.size(), 3 * N);
  CHECK_EQ(s3.ev.size(), 3 * N);
  CHECK_EQ(s3.ev_se.size(), 3 * N);
  CHECK_EQ(s3.equity.size(), 3 * N);
  CHECK_EQ(s3.eqr.size(), 3 * N);
  CHECK_EQ(s3.matchups.size(), 3 * N);
  CHECK(s3.reach[0 * N + size_t(aks)] == 0.25f && s3.reach[1 * N + size_t(aks)] == 0.50f &&
        s3.reach[2 * N + size_t(aks)] == 0.75f);
  CHECK(s3.ev[0 * N + size_t(aks)] == 110.f && s3.ev[1 * N + size_t(aks)] == 220.f &&
        s3.ev[2 * N + size_t(aks)] == 330.f);
  CHECK(s3.ev_se[1 * N + size_t(aks)] == 12.f);
  CHECK(s3.matchups[2 * N + size_t(aks)] == 30.f);

  // After a fold in the 6-seat pot: live_seats {1, 5} maps to {0, 2}, pot_seats stays {0, 1, 2}.
  const api::NodeView s3_fold = three_seat_pot_view(after_fold);
  CHECK_EQ(s3_fold.seats.size(), size_t(3));
  CHECK(s3_fold.pot_seats == (api::I32Vec{0, 1, 2}));
  CHECK(s3_fold.live_seats == (api::I32Vec{0, 2}));

  // Already 3-seat {0, 1, 2} returns unchanged; non-3-way returns unchanged.
  CHECK(three_seat_pot_view(s3).seats[0].id == "BB");
  CHECK(three_seat_pot_view(pre).seats.size() == 6);
}

TEST(app_bp3_link_info_root_values_and_permute) {
  // 3-way derived_from parsing and relinking.
  const json df3 = {{"kind", "mw3_flop_projection"},
                    {"solution_id", "0190a000-0000-7000-8000-000000000003"},
                    {"path", "R250/C/C/DQsJh2h"},
                    {"root", "R250/C/C"},
                    {"board", "QsJh2h"},
                    {"seat_ids", {"SB", "BB", "BTN"}},
                    {"translation", {{"prefix", "R250/C/C/DQsJh2h"}, {"suit_map", {0, 1, 2, 3}}}}};
  const auto info3 = parse_exact_link(df3.dump());
  CHECK(info3.has_value());
  CHECK(info3->kind == "mw3_flop_projection" && info3->is_three_way());
  CHECK(info3->seat_ids == (std::vector<std::string>{"SB", "BB", "BTN"}));

  const json df2 = {{"kind", "hu_flop_projection"},
                    {"path", "C/X/DQsJh2h"},
                    {"root", "C/X"},
                    {"board", "QsJh2h"},
                    {"seat_ids", {"BB", "SB"}},
                    {"translation", {{"prefix", "C/X/DQsJh2h"}, {"suit_map", {0, 1, 2, 3}}}}};
  const auto info2 = parse_exact_link(df2.dump());
  CHECK(info2 && !info2->is_three_way());

  const SuitPerm map{2, 3, 0, 1};  // c<->h, d<->s
  const std::string relinked = relink(df3.dump(), "R250/C/C/DQdJc2c", map);
  const auto ri = parse_exact_link(relinked);
  CHECK(ri && ri->is_three_way() && ri->board == "QdJc2c" && ri->suit_map == map);
  const api::PathTranslation fwd = api::to_projected_path(relinked, "R250/C/C/DQdJc2c/X/X/X/D3d", {});
  CHECK(fwd.status.ok() && fwd.path == "X/X/X/D3s");
  const api::PathTranslation back = api::to_blueprint_path(relinked, "X/X/X/D3s", {});
  CHECK(back.status.ok() && back.path == "R250/C/C/DQdJc2c/X/X/X/D3d");

  // 3-seat RootValues from a 6-seat blueprint node + 3-seat exact node.
  RootValues rv;
  CHECK(!rv.has_blueprint() && !rv.has_exact() && root_values_text(rv, NumberFormat{}).empty());
  const api::NodeView bp_6 = six_seat_3way_node(false);
  set_blueprint_root(rv, bp_6);
  CHECK(rv.has_blueprint() && !rv.has_exact());
  CHECK(rv.seats == (std::vector<std::string>{"BB", "CO", "BTN"}) && rv.pot == 900.0);
  NumberFormat bb;
  bb.units = Units::kBigBlinds;
  bb.big_blind = 100;
  const std::string bp_only = root_values_text(rv, bb);
  CHECK(bp_only.find("Root EV, blueprint (≈) → exact:") != std::string::npos);
  CHECK(bp_only.find("BB 2.5 bb → –") != std::string::npos);
  CHECK(bp_only.find("CO 3.0 bb → –") != std::string::npos);
  CHECK(bp_only.find("BTN 3.5 bb → –") != std::string::npos);

  api::NodeView ex_3;
  ex_3.header.pot = 900;
  ex_3.seats = {{0, "BB", "OOP"}, {1, "CO", "MID"}, {2, "BTN", "IP"}};
  ex_3.seat_ev = {220, 310, 370};
  ex_3.seat_equity = {0.27, 0.33, 0.40};
  set_exact_root(rv, ex_3);
  CHECK(rv.has_exact());
  const std::string both = root_values_text(rv, bb);
  CHECK(both.find("BB 2.5 bb → 2.2 bb") != std::string::npos);
  CHECK(both.find("CO 3.0 bb → 3.1 bb") != std::string::npos);
  CHECK(both.find("BTN 3.5 bb → 3.7 bb") != std::string::npos);

  // Mismatched seat count (2-seat exact applied to 3-seat blueprint RootValues) is ignored safely.
  RootValues guard = rv;
  api::NodeView ex_2;
  ex_2.header.pot = 900;
  ex_2.seats = {{0, "BB", "OOP"}, {1, "BTN", "IP"}};
  ex_2.seat_ev = {400, 500};
  set_exact_root(guard, ex_2);
  CHECK(guard.exact_ev == rv.exact_ev);

  // mw3_estimate_prefers_c16 covers all memory cases cleanly (including both > RAM and avail == 0).
  {
    api::Estimate err_est;
    err_est.status = {api::Code::kInvalidArgument, "bad", ""};
    CHECK(!mw3_estimate_prefers_c16(err_est));

    api::Estimate fits;
    fits.bytes = 2'000'000'000ULL;
    fits.bytes_available = 16'000'000'000ULL;
    fits.fits_ram = true;
    CHECK(!mw3_estimate_prefers_c16(fits));

    // f32 > 95% threshold -> prefers c16.
    api::Estimate near_limit = fits;
    near_limit.bytes = 15'500'000'000ULL;
    CHECK(mw3_estimate_prefers_c16(near_limit));

    // f32 exceeds RAM and c16 fits -> prefers c16.
    api::Estimate f32_oom;
    f32_oom.bytes = 20'000'000'000ULL;
    f32_oom.bytes_available = 16'000'000'000ULL;
    f32_oom.fits_ram = false;
    f32_oom.details_json = R"({"arena_c16_bytes":10000000000,"rank_bytes":500000000})";
    CHECK(mw3_estimate_prefers_c16(f32_oom));

    // Both f32 AND c16 exceed RAM -> still prefers c16 so c16's smaller requirement is attempted/reported.
    api::Estimate both_oom = f32_oom;
    both_oom.details_json = R"({"arena_c16_bytes":18000000000,"rank_bytes":500000000})";
    CHECK(mw3_estimate_prefers_c16(both_oom));

    // bytes_available == 0 behaves consistently with fits_ram regardless of details_json.
    api::Estimate zero_avail_ok;
    zero_avail_ok.bytes = 1'000'000ULL;
    zero_avail_ok.bytes_available = 0;
    zero_avail_ok.fits_ram = true;
    zero_avail_ok.details_json = R"({"arena_c16_bytes":500000,"rank_bytes":100000})";
    CHECK(!mw3_estimate_prefers_c16(zero_avail_ok));

    api::Estimate zero_avail_fail = zero_avail_ok;
    zero_avail_fail.fits_ram = false;
    CHECK(mw3_estimate_prefers_c16(zero_avail_fail));
  }

  // 3-seat permute_node_suits moves all 3 seat rows cleanly.
  const api::NodeView s3 = three_seat_pot_view(bp_6);
  const api::NodeView p3 = permute_node_suits(s3, map);
  const int aks = combo_index(C("As"), C("Ks"));
  const int akd = combo_index(C("Ad"), C("Kd"));
  CHECK_EQ(p3.reach.size(), 3 * N);
  CHECK(p3.reach[0 * N + size_t(akd)] == 0.25f && p3.reach[1 * N + size_t(akd)] == 0.50f &&
        p3.reach[2 * N + size_t(akd)] == 0.75f);
  CHECK(p3.reach[2 * N + size_t(aks)] == 0.f);
}

TEST(app_bp3_three_way_linked_exact_solve) {
  const test::SmallOpenValueBudget values;
  CHECK(!three_handed_blueprint_file().empty());
  if (three_handed_blueprint_file().empty()) return;
  test::TempDir tmp("bp3_mw3");
  std::string flop_path;
  std::string iso_flop_path;
  std::string saved_exact_file;

  {
    ManualPoster ui;
    // Even with hu_postflop_stub as the HU engine, 3-way projections must route to mw3_postflop.
    AppModel app(paths_in(tmp), ui.poster(), "hu_postflop_stub");
    app.load();
    configure(app, tmp, 0.3, 4);

    api::Status err;
    Workspace* bp = app.open(three_handed_blueprint_file(), &err);
    CHECK(bp != nullptr);
    if (!bp) return;
    CHECK(until(app, ui, 60, [&] { return bp->loader().phase() == SolutionLoader::Phase::kOpen; }));
    CHECK(settled(app, ui, *bp));
    CHECK(bp->preflop() && bp->seat_count() == 3);

    // BTN raises, SB and BB call -> 3-way flop root.
    SolutionRef sol = bp->browser().source();
    CHECK(bool(sol));
    if (!sol) return;
    std::string pre = child_by_kind(*sol, "", api::ActionKind::kRaise);
    pre = child_by_kind(*sol, pre, api::ActionKind::kCall);
    pre = child_by_kind(*sol, pre, api::ActionKind::kCall);
    CHECK(!pre.empty());
    if (pre.empty()) return;

    flop_path = pre + "/DQsJs2s";
    iso_flop_path = pre + "/DQdJd2d";

    bp->browser().go_to(flop_path);
    CHECK(at(app, ui, *bp, flop_path));
    const api::NodeView& fn = bp->browser().snapshot()->node();
    CHECK(fn.status.ok() && three_way_pot(fn) && exact_solve_applies(fn));

    // Pending link bar before availability lookup.
    LinkBar bar = app.link_bar(*bp);
    CHECK(bar.visible && bar.text.find("3-way flop") != std::string::npos);
    CHECK(bar.buttons.size() == 1 && bar.buttons[0].id == "analysis.solve_exact");

    // Availability lookup finds no exact solve yet.
    bool looked = false;
    app.exact_availability(*bp, [&](const AppModel::ExactAvailability& a) {
      looked = true;
      CHECK(a.status.ok() && a.root_path == flop_path && !a.hit && a.spot_key.starts_with("3:"));
    });
    CHECK(until(app, ui, 30, [&] { return looked; }));
    bar = app.link_bar(*bp);
    CHECK(bar.visible && bar.text.find("3-way flop: no exact solution yet") != std::string::npos);

    // Solve This Flop Exactly -> opens linked mw3_postflop window.
    const api::Projection proj = sol->project(flop_path);
    CHECK(proj.status.ok() && proj.seats.size() == 3 && proj.seat_ids.size() == 3);
    if (!proj.status.ok()) return;

    Done d;
    app.solve_flop_exactly(*bp, d.fn());
    CHECK(until(app, ui, 30, [&] { return d.called; }));
    CHECK(d.r.status.ok() && d.r.created && d.r.solving && d.r.window && d.r.path == "-");
    CHECK(d.r.message.find("3-way") != std::string::npos);
    Workspace* ex = d.r.window;
    if (!ex) return;
    CHECK(ex->three_way() && !ex->preflop() && ex->engine_id() == "mw3_postflop");
    CHECK(ex->exact_autosave() && ex->exact_link() && ex->exact_link()->blueprint == bp);
    CHECK(ex->exact_link()->root.has_blueprint() && ex->exact_link()->root.seats.size() == 3);
    const json opts = json::parse(ex->document().doc().engine->options_json);
    CHECK(opts.contains("derived_from") && opts["derived_from"] == json::parse(proj.derived_from_json));
    CHECK(opts["derived_from"].value("kind", "") == "mw3_flop_projection");

    // Wait for mw3_postflop to build, finish 4 iterations, and autosave.
    CHECK(until(app, ui, 180, [&] { return ex->job().state() == api::JobState::kFinished && ex->job().solution_saved(); }));
    const auto& saved = ex->job().last_save();
    CHECK(saved && saved->status.ok() && fs::path(saved->file).parent_path() == tmp / "library" / "Solutions");
    saved_exact_file = saved ? saved->file : "";
    CHECK(derived_from_of(ex->browser().source()->provenance_json()) == json::parse(proj.derived_from_json).dump());
    const api::SolutionProbe probe = api::probe_solution(saved_exact_file);
    CHECK(probe.status.ok() && json::parse(probe.header_json)["provenance"]["derived_from"] ==
                                   json::parse(proj.derived_from_json));

    // Blueprint link bar now reports the live exact 3-way solution.
    CHECK(app.availability(*bp) && app.availability(*bp)->hit && app.availability(*bp)->hit->window == ex);
    bar = app.link_bar(*bp);
    CHECK(bar.text.find("Exact 3-way solution available") != std::string::npos);
    CHECK(bar.buttons.size() == 1 && bar.buttons[0].title == "Open Exact Solution");

    // Exact window link bar + 3-seat root EVs.
    bar = app.link_bar(*ex);
    CHECK(bar.visible && bar.text.find("3-way projection of " + flop_path) != std::string::npos);
    CHECK(bar.buttons.size() == 2 && bar.buttons[0].id == "analysis.from_blueprint" &&
          bar.buttons[1].id == "analysis.compare_blueprint");
    bool rooted = false;
    app.refresh_exact_root(*ex, [&] { rooted = true; });
    CHECK(until(app, ui, 30, [&] { return rooted; }));
    const RootValues& rv = ex->exact_link_state()->root;
    CHECK(rv.has_blueprint() && rv.has_exact() && rv.seats.size() == 3);
    CHECK(rv.exact_ev.size() == 3 && std::isfinite(rv.exact_ev[0]) && std::isfinite(rv.exact_ev[1]) &&
          std::isfinite(rv.exact_ev[2]));
    CHECK(app.link_bar(*ex).detail.find(" → ") != std::string::npos);

    // Navigate down the exact tree, jump back via From Blueprint, and run Compare with Blueprint.
    CHECK(settled(app, ui, *ex));
    ex->browser().go_to("X");
    CHECK(at(app, ui, *ex, "X"));
    Done back;
    app.open_blueprint_of(*ex, back.fn());
    CHECK(back.called && back.r.status.ok() && back.r.window == bp && back.r.path == flop_path + "/X");
    CHECK(at(app, ui, *bp, flop_path + "/X"));

    bool compared = false;
    AppModel::CrossCompare cc;
    app.compare_with_blueprint(*ex, [&](const AppModel::CrossCompare& c) {
      compared = true;
      cc = c;
    });
    CHECK(until(app, ui, 30, [&] { return compared; }));
    CHECK(cc.status.ok() && cc.before.header.path == flop_path + "/X" && cc.after.header.path == "X");
    CHECK_EQ(cc.before.seats.size(), size_t(3));
    CHECK_EQ(cc.after.seats.size(), size_t(3));
    for (size_t i = 0; i < 3; ++i) CHECK(cc.before.seats[i].id == cc.after.seats[i].id);
    CHECK_EQ(cc.before.header.actions.size(), cc.after.header.actions.size());
    CompareNodesModel cmp;
    cmp.set_nodes(cc.before, cc.after, cc.before_label, cc.after_label);
    CHECK(cmp.valid() && cmp.seat_labels().size() == 3 && cmp.diff_grid().cells.size() == size_t(api::kNumClasses));

    // Close exact window -> suit-isomorphic flop reopens the saved solve with a non-identity suit_map.
    app.close_window(ex);
    bp->browser().go_to(iso_flop_path + "/X");
    CHECK(at(app, ui, *bp, iso_flop_path + "/X"));
    Done iso;
    app.solve_flop_exactly(*bp, iso.fn());
    CHECK(until(app, ui, 30, [&] { return iso.called; }));
    CHECK(iso.r.status.ok() && iso.r.created && !iso.r.solving && iso.r.window && iso.r.path == "X");
    Workspace* ex2 = iso.r.window;
    if (!ex2) return;
    CHECK(until(app, ui, 30, [&] {
      return ex2->loader().phase() == SolutionLoader::Phase::kOpen && ex2->browser().snapshot() &&
             !ex2->browser().loading();
    }));
    CHECK(!is_identity(ex2->exact_link()->suit_map));
    compared = false;
    app.compare_with_blueprint(*ex2, [&](const AppModel::CrossCompare& c) {
      compared = true;
      cc = c;
    });
    CHECK(until(app, ui, 30, [&] { return compared; }));
    CHECK(cc.status.ok() && cc.before.header.board == cc.after.header.board && cc.before.seats.size() == 3 &&
          cc.after.seats.size() == 3);

    app.close_window(ex2);
    app.close_window(bp);
  }

  // Fresh session: Store indexes the saved mw3_postflop .isol by spot_key; Solve Further re-solves Standard save.
  {
    ManualPoster ui;
    AppModel app(paths_in(tmp), ui.poster(), "hu_postflop_stub");
    app.load();
    configure(app, tmp, 0.01, 4);  // stricter target than the 4-iter saved solve so Solve Further is offered

    api::Status err;
    Workspace* bp = app.open(three_handed_blueprint_file(), &err);
    CHECK(bp != nullptr);
    if (!bp) return;
    CHECK(until(app, ui, 60, [&] { return bp->loader().phase() == SolutionLoader::Phase::kOpen; }));
    CHECK(settled(app, ui, *bp));
    bp->browser().go_to(iso_flop_path);
    CHECK(at(app, ui, *bp, iso_flop_path));

    Done hit;
    app.solve_flop_exactly(*bp, hit.fn());
    CHECK(until(app, ui, 30, [&] { return hit.called; }));
    CHECK(hit.r.status.ok() && !hit.r.solving && hit.r.window);
    Workspace* ex = hit.r.window;
    if (!ex) return;
    CHECK(ex->browse_mode() && ex->solution_file() == fs::path(saved_exact_file));
    CHECK(until(app, ui, 30, [&] {
      return ex->loader().phase() == SolutionLoader::Phase::kOpen && ex->browser().snapshot() &&
             !ex->browser().loading();
    }));
    CHECK(ex->exact_link() && ex->exact_link()->offer_solve_further);
    LinkBar bar = app.link_bar(*ex);
    CHECK(bar.buttons.size() == 3 && bar.buttons[2].id == "analysis.solve_further");

    Done sf;
    app.solve_further(*ex, sf.fn());
    CHECK(!sf.called);  // mw3_prefers_c16 runs off the UI thread on exact_worker_
    CHECK(until(app, ui, 30, [&] { return sf.called; }));
    CHECK(sf.r.status.ok() && sf.r.created && sf.r.solving && sf.r.window && sf.r.window != ex);
    if (sf.r.window) {
      CHECK(sf.r.window->engine_id() == "mw3_postflop" && sf.r.window->exact_autosave());
      CHECK(until(app, ui, 180, [&] { return sf.r.window->job().state() == api::JobState::kFinished; }));
      app.close_window(sf.r.window);
    }
    app.close_window(ex);
    app.close_window(bp);
  }
}

TEST(app_bp3_six_max_three_way_pot_and_postflop_fold) {
  const test::SmallOpenValueBudget values;
  // Build a compact 6-max blueprint with tight ranges and an all-in-only 3-way postflop tree so
  // three_seat_pot_view() actually slices 6 seats -> 3 seats across root EVs, From Blueprint,
  // Compare with Blueprint, and postflop-fold (2 live seats inside a 3-way pot) nodes.
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", "nlhe"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  const char* ids[6] = {"SB", "BB", "UTG", "HJ", "CO", "BTN"};
  const char* ranges[6] = {"AA,KK,QQ", "QQ,JJ,TT,AQs", "AA,KK", "KK,QQ", "AA,KK,QQ,AKs", "JJ,TT,99,KQs"};
  s["seats"] = json::array();
  for (int i = 0; i < 6; ++i) {
    s["seats"].push_back({{"id", ids[i]}, {"stack", 600}, {"range", ranges[i]}});
  }
  s["start"] = {{"street", "preflop"}};
  json t3 = {{"kind", "sizes"}, {"syntax", "engine"}, {"raise_cap", {1, 1, 1}}};
  for (const char* st : {"flop", "turn", "river"})
    t3["sizes"][st] = {{{"role", "OOP"}, {"bet", "a"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "a"}, {"raise", "a"}}};
  s["tree"] = {{"kind", "rules"},
               {"max_postflop_players", 3},
               {"preflop", read_json("schemas/examples/v2/6max_100bb.ispot")["spot"]["tree"]["preflop"]},
               {"postflop", json::array({{{"when", {{"players", 3}}}, {"tree", t3}}})}};

  test::TempDir tmp("bp3_6max");
  const fs::path bp_file = tmp / "bp6_3way.isol";
  {
    const std::string opts =
        R"({"mode":"deterministic","traversals_per_iteration":1024,"batch":128,"seed":11,)"
        R"("abstraction":{"fingerprint":"synthetic:mod:4,4,4"},"buckets":{"flop":4,"turn":4,"river":4},)"
        R"("value_deals":512,"metric_deals":512,"showdown":"dealt"})";
    api::Status st;
    JobRef job(api::job_create("nlhe_mccfr", st), gs_api_job_release);
    CHECK(st.ok() && bool(job));
    if (!job) return;
    CHECK(job->build(s.dump(), {"nlhe_mccfr", 2, api::Performance::kBalanced, opts}).ok());
    api::Progress p = job->progress(0);
    for (int i = 0; i < 3000 && p.state != api::JobState::kReady && p.state != api::JobState::kFailed; ++i)
      p = job->wait_progress(p.seq, 100, 0);
    CHECK(p.state == api::JobState::kReady);
    if (p.state != api::JobState::kReady) return;
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 2;
    CHECK(job->go(t).ok());
    for (int i = 0; i < 3000 && p.state != api::JobState::kFinished && p.state != api::JobState::kFailed; ++i)
      p = job->wait_progress(p.seq, 100, 0);
    CHECK(p.state == api::JobState::kFinished);
    if (p.state != api::JobState::kFinished) return;
    CHECK(job->save(bp_file.string(), api::SaveMode::kStandard).status.ok());
  }

  ManualPoster ui;
  AppModel app(paths_in(tmp), ui.poster(), "hu_postflop_stub");
  app.load();
  configure(app, tmp, 0.3, 4);

  api::Status err;
  Workspace* bp = app.open(bp_file, &err);
  CHECK(bp != nullptr);
  if (!bp) return;
  CHECK(until(app, ui, 60, [&] { return bp->loader().phase() == SolutionLoader::Phase::kOpen; }));
  CHECK(settled(app, ui, *bp));
  CHECK(bp->preflop() && bp->seat_count() == 6);

  // UTG folds, HJ folds, CO raises, BTN calls, SB folds, BB calls -> 3-way pot among {BB, CO, BTN}.
  SolutionRef sol = bp->browser().source();
  CHECK(bool(sol));
  if (!sol) return;
  std::string pre = child_by_kind(*sol, "", api::ActionKind::kFold);   // UTG F
  pre = child_by_kind(*sol, pre, api::ActionKind::kFold);              // HJ F
  pre = child_by_kind(*sol, pre, api::ActionKind::kRaise);             // CO R
  pre = child_by_kind(*sol, pre, api::ActionKind::kCall);              // BTN C
  pre = child_by_kind(*sol, pre, api::ActionKind::kFold);              // SB F
  pre = child_by_kind(*sol, pre, api::ActionKind::kCall);              // BB C
  CHECK(!pre.empty());
  if (pre.empty()) return;

  const std::string flop_path = pre + "/DQsJs2s";
  bp->browser().go_to(flop_path);
  CHECK(at(app, ui, *bp, flop_path));
  const api::NodeView& bp_flop = bp->browser().snapshot()->node();
  CHECK_EQ(bp_flop.seats.size(), size_t(6));
  CHECK_EQ(bp_flop.pot_seats.size(), size_t(3));
  CHECK(three_way_pot(bp_flop) && exact_solve_applies(bp_flop));

  // Solve This Flop Exactly -> linked 3-way mw3_postflop solve on {BB, CO, BTN}.
  Done d;
  app.solve_flop_exactly(*bp, d.fn());
  CHECK(until(app, ui, 30, [&] { return d.called; }));
  CHECK(d.r.status.ok() && d.r.created && d.r.solving && d.r.window);
  Workspace* ex = d.r.window;
  if (!ex) return;
  CHECK(ex->three_way() && ex->engine_id() == "mw3_postflop");
  CHECK(ex->exact_link() && ex->exact_link()->root.seats == (std::vector<std::string>{"BB", "CO", "BTN"}));
  CHECK(until(app, ui, 180, [&] { return ex->job().state() == api::JobState::kFinished && ex->job().solution_saved(); }));

  // Compare with Blueprint at root: 6-seat blueprint sliced to 3 seats [BB, CO, BTN].
  CHECK(settled(app, ui, *ex));
  {
    bool compared = false;
    AppModel::CrossCompare cc;
    app.compare_with_blueprint(*ex, [&](const AppModel::CrossCompare& c) {
      compared = true;
      cc = c;
    });
    CHECK(until(app, ui, 30, [&] { return compared; }));
    CHECK(cc.status.ok() && cc.before.seats.size() == 3 && cc.after.seats.size() == 3);
    CHECK(cc.before.seats[0].id == "BB" && cc.before.seats[1].id == "CO" && cc.before.seats[2].id == "BTN");
    for (size_t i = 0; i < 3; ++i) CHECK(cc.before.seats[i].id == cc.after.seats[i].id);
    CHECK(cc.before.pot_seats == (api::I32Vec{0, 1, 2}));
    CHECK(cc.before.live_seats == (api::I32Vec{0, 1, 2}));
    CompareNodesModel cmp;
    cmp.set_nodes(cc.before, cc.after, cc.before_label, cc.after_label);
    CHECK(cmp.valid() && cmp.seat_labels().size() == 3);
  }

  // Navigate to a postflop-fold node (2 live seats inside a 3-way pot): BB checks, CO jams, BTN folds -> BB faces jam.
  SolutionRef ex_sol = ex->browser().source();
  CHECK(bool(ex_sol));
  if (!ex_sol) return;
  std::string fold_sub = child_by_kind(*ex_sol, "-", api::ActionKind::kCheck);
  CHECK(!fold_sub.empty());
  {
    api::NodeQuery nq;
    nq.path = fold_sub;
    nq.fields = 0;
    const api::NavResult nr = ex_sol->navigate(nq);
    std::string jam;
    for (const auto& a : nr.node.header.actions) {
      if (a.kind == api::ActionKind::kAllIn || a.kind == api::ActionKind::kBet) {
        jam = fold_sub + "/" + a.token;
        break;
      }
    }
    CHECK(!jam.empty());
    fold_sub = child_by_kind(*ex_sol, jam, api::ActionKind::kFold);
  }
  CHECK(!fold_sub.empty());
  if (fold_sub.empty()) return;

  ex->browser().go_to(fold_sub);
  CHECK(at(app, ui, *ex, fold_sub));
  const api::NodeView& ex_fold = ex->browser().snapshot()->node();
  CHECK_EQ(ex_fold.seats.size(), size_t(3));
  CHECK(ex_fold.live_seats == (api::I32Vec{0, 1}));  // BB and CO live, BTN folded

  // From Blueprint navigates 6-max blueprint to the matching postflop-fold node.
  Done back;
  app.open_blueprint_of(*ex, back.fn());
  CHECK(back.called && back.r.status.ok() && back.r.window == bp && back.r.path == flop_path + "/" + fold_sub);
  CHECK(at(app, ui, *bp, flop_path + "/" + fold_sub));
  const api::NodeView& bp_fold = bp->browser().snapshot()->node();
  CHECK_EQ(bp_fold.seats.size(), size_t(6));
  CHECK_EQ(bp_fold.pot_seats.size(), size_t(3));
  CHECK_EQ(bp_fold.live_seats.size(), size_t(2));
  CHECK(three_way_pot(bp_fold) && exact_solve_applies(bp_fold));

  // Compare with Blueprint at the postflop-fold node: three_seat_pot_view() maps 6-seat live_seats -> {0, 1}.
  {
    bool compared = false;
    AppModel::CrossCompare cc;
    app.compare_with_blueprint(*ex, [&](const AppModel::CrossCompare& c) {
      compared = true;
      cc = c;
    });
    CHECK(until(app, ui, 30, [&] { return compared; }));
    CHECK(cc.status.ok() && cc.before.header.path == flop_path + "/" + fold_sub && cc.after.header.path == fold_sub);
    CHECK_EQ(cc.before.seats.size(), size_t(3));
    CHECK_EQ(cc.after.seats.size(), size_t(3));
    CHECK(cc.before.pot_seats == (api::I32Vec{0, 1, 2}));
    CHECK(cc.before.live_seats == (api::I32Vec{0, 1}));
    CHECK(cc.after.live_seats == (api::I32Vec{0, 1}));
    CHECK_EQ(cc.before.header.actor, cc.after.header.actor);
    CHECK_EQ(cc.before.header.actions.size(), cc.after.header.actions.size());
    CompareNodesModel cmp;
    cmp.set_nodes(cc.before, cc.after, cc.before_label, cc.after_label);
    CHECK(cmp.valid() && cmp.seat_labels().size() == 3);
  }

  app.close_window(ex);
  app.close_window(bp);
}
