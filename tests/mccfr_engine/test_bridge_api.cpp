// MC11: the heads-up bridge from a blueprint to exact solves (docs/design/mc11.md): Solution::project (the spot,
// its ranges against the blueprint's reach, derived_from), the projection round trip over every template node
// with path translation both ways, an exact solve of the projection with derived_from in its provenance and
// saved file, path translation and suit maps (isomorphic flops, permuted spots), the abstract strategy copied
// out of the backend against NodeView, and Solution::evaluate_flop (T1-T3) on a tiny spot, with and without
// suit isomorphism. Synthetic buckets (synthetic:mod:8,8,8): no gs.abs/1 file.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <thread>

#include "api/flop_eval.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "mccfr_engine/preflop_backend.hpp"
#include "session/solve_backend.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
using namespace gs::api;
using nlohmann::json;

namespace {

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = Ref<Job, gs_api_job_release>;
using SolRef = Ref<Solution, gs_api_solution_release>;

Progress wait_for(Job& j, JobState s, double seconds = 300) {
  const auto t0 = std::chrono::steady_clock::now();
  Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

fs::path scratch(const std::string& name) {
  const fs::path d = fs::temp_directory_path() / "gpusolver_mc11_tests";
  fs::create_directories(d);
  return d / name;
}

json read_json(const fs::path& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

// Heads-up 6 bb, the HU blueprint example's preflop rules, one bet size a street (the MC10 tests' spot,
// shallower: the flop's exact solves and best responses, the tests' time here, grow with the tree's depth).
std::string spot() {
  const fs::path ex = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "hu_100bb_blueprint.ispot";
  json s = read_json(ex)["spot"];
  for (json& seat : s["seats"]) seat["stack"] = 600;
  json& e = s["tree"]["postflop"][0]["tree"];
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : e["sizes"][st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  e["raise_cap"] = {1, 1, 1};
  return s.dump();
}

const std::string kOpts =
    R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":5,)"
    R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
    R"("value_deals":2048,"metric_deals":2048,"showdown":"dealt"})";  // nothing is generated

const std::string kRoot = "C/X";              // limped pot: SB completes, BB checks
const std::string kFlop = "C/X/DQsJh2h";      // BB (OOP) acts first on QsJh2h

// The blueprint (4 rounds, deterministic): a live job, or its Standard save (built once per test run).
bool run_blueprint(JobRef& job, const std::string& spot_json = spot(), uint32_t rounds = 4) {
  Status cs;
  job.p = job_create("nlhe_mccfr", cs);
  if (!job) return false;
  EngineOptions eo{"nlhe_mccfr", 2, Performance::kBalanced, kOpts};
  if (!job->build(spot_json, eo).ok()) return false;
  if (wait_for(*job.p, JobState::kReady).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = rounds;
  job->go(t);
  return wait_for(*job.p, JobState::kFinished).state == JobState::kFinished;
}
struct Blueprint {
  fs::path file;
};
const Blueprint& blueprint() {
  static const Blueprint b = [] {
    Blueprint x;
    JobRef job;
    if (!run_blueprint(job)) return x;
    const fs::path f = scratch("bp.gsol");
    if (job->save(f.string(), SaveMode::kStandard).status.ok()) x.file = f;
    return x;
  }();
  return b;
}

NavResult nav(Solution& s, const std::string& path, uint32_t fields = kStrategy) {
  NodeQuery q;
  q.path = path;
  q.fields = fields;
  q.with_line = false;
  return s.navigate(q);
}

// The cards of a template path's D* steps: the turn 3c, the river 4d (neither on QsJh2h).
std::string concrete(const std::string& tmpl) {
  std::string out;
  int deals = 0;
  for (size_t i = 0; i < tmpl.size();) {
    if (tmpl.compare(i, 2, "D*") == 0) {
      out += deals++ == 0 ? "D3c" : "D4d";
      i += 2;
    } else {
      out += tmpl[i++];
    }
  }
  return out;
}

std::vector<float> range_weights(const std::string& text) {
  const RangeParse r = parse_range(text);
  return std::vector<float>(r.weights.begin(), r.weights.end());
}

}  // namespace

TEST(mc11_project_live_blueprint) {
  JobRef job;
  CHECK(run_blueprint(job));
  if (!job) return;
  SolRef live(job->solution());
  const Projection p = live->project(kFlop);
  CHECK(p.status.ok());
  if (!p.status.ok()) {
    std::fprintf(stderr, "  project: %s\n", p.status.message.c_str());
    return;
  }
  CHECK(p.root_path == kFlop && p.projected_path == "-" && p.blueprint_tree);
  CHECK(p.seats == I32Vec({0, 1}));
  CHECK(p.seat_ids == StringVec({"BB", "SB"}));
  CHECK(p.pot == 200 && p.stack == 500);
  CHECK(p.spot_key.rfind("3:", 0) == 0);
  const json s = json::parse(p.spot_json);
  CHECK(s["schema"] == "gs.spot/2");
  CHECK(s["start"]["street"] == "flop" && s["start"]["board"] == "QsJh2h");
  CHECK(s["start"]["pot"].get<double>() == 200);
  CHECK(s["seats"][0]["id"] == "BB" && s["seats"][1]["id"] == "SB");
  CHECK(s["seats"][0]["stack"].get<double>() == 500 && s["seats"][1]["stack"].get<double>() == 500);
  // Ranges: each seat's reach at the flop root, board combos removed, exactly (range text round-trips floats).
  const NavResult fr = nav(*live.p, kRoot, kReach);
  CHECK(fr.status.ok() && fr.node.reach.size() == 2 * size_t(gs::kNumCombos));
  const gs::CardMask board = gs::mask_of(*gs::parse_cards("QsJh2h"));
  for (int k = 0; k < 2; ++k) {
    const std::vector<float> w = range_weights(s["seats"][size_t(k)]["range"].get<std::string>());
    double combos = 0;
    int bad = 0;
    for (int c = 0; c < gs::kNumCombos; ++c) {
      const float want = (gs::combo_mask(c) & board) ? 0.f : fr.node.reach[size_t(k) * gs::kNumCombos + size_t(c)];
      if (w[size_t(c)] != want) ++bad;
      combos += want;
    }
    CHECK(bad == 0);
    CHECK(std::abs(p.combos[size_t(k)] - combos) < 1e-6 * combos);
  }
  // derived_from: the source, the path, the translation.
  const json df = json::parse(p.derived_from_json);
  CHECK(df["kind"] == "hu_flop_projection");
  CHECK(df["path"] == kFlop && df["root"] == kRoot && df["board"] == "QsJh2h");
  CHECK(df["solution_id"] == "");  // a live job has no solution id until it is saved
  CHECK(df["engine"] == "nlhe_mccfr" && df["iteration"].get<int>() == 4);
  CHECK(df["seats"] == json({0, 1}) && df["seat_ids"] == json({"BB", "SB"}));
  CHECK(df["abstraction"] == "synthetic:mod:8,8,8" && df["tree"] == "blueprint");
  CHECK(df["translation"]["prefix"] == kFlop && df["translation"]["suit_map"] == json({0, 1, 2, 3}));

  // Any flop card order; a node below the flop decision names its projected path.
  const Projection p2 = live->project("C/X/D2hQsJh");
  CHECK(p2.status.ok() && p2.root_path == kFlop && p2.spot_json == p.spot_json);
  const NavResult fl = nav(*live.p, kFlop);
  CHECK(fl.status.ok() && fl.node.header.actions.size() >= 2);
  const std::string bet = fl.node.header.actions[1].token;
  const Projection p3 = live->project(kFlop + "/" + bet + "/C");
  CHECK(p3.status.ok() && p3.projected_path == bet + "/C" && p3.spot_json == p.spot_json);
  // A chosen tree (ProjectQuery::tree_json) replaces the blueprint's.
  ProjectQuery q;
  q.path = kFlop;
  q.tree_json = R"({"kind":"sizes","syntax":"pio","sizes":{"flop":[{"role":"OOP","bet":"33","raise":""},)"
                R"({"role":"IP","bet":"33","raise":""}],"turn":[{"role":"OOP","bet":"75","raise":""},)"
                R"({"role":"IP","bet":"75","raise":""}],"river":[{"role":"OOP","bet":"75","raise":""},)"
                R"({"role":"IP","bet":"75","raise":""}]}})";
  const Projection pc = live->project(q);
  CHECK(pc.status.ok() && !pc.blueprint_tree);
  CHECK(json::parse(pc.derived_from_json)["tree"] == "chosen");
  CHECK(pc.spot_key != p.spot_key);
  // Review fix: a node below the flop is named in the chosen tree, not the blueprint's: the chosen tree's 33 % bet
  // exists there (the blueprint bets 50 %), the blueprint's own bet does not.
  const TreeDescription cd = describe_tree(pc.spot_json, "-", 1);
  CHECK(cd.status.ok() && !cd.outline.nodes.empty() && cd.outline.nodes[0].actions.size() >= 2);
  if (cd.status.ok() && !cd.outline.nodes.empty() && cd.outline.nodes[0].actions.size() >= 2) {
    const std::string cbet = cd.outline.nodes[0].actions[1].token;
    CHECK(cbet != bet);
    ProjectQuery qb = q;
    qb.path = kFlop + "/" + cbet + "/C/D3c";
    const Projection pb = live->project(qb);
    if (!pb.status.ok()) std::fprintf(stderr, "  project %s: %s\n", qb.path.c_str(), pb.status.message.c_str());
    CHECK(pb.status.ok() && pb.projected_path == cbet + "/C/D3c" && pb.spot_json == pc.spot_json);
    qb.path = kFlop + "/" + bet;
    CHECK(live->project(qb).status.code == Code::kNotFound);
  }

  // Errors.
  CHECK(live->project(kRoot).status.code == Code::kInvalidArgument);           // no flop
  CHECK(live->project("C").status.code == Code::kInvalidArgument);             // not a flop root
  CHECK(live->project("-").status.code == Code::kInvalidArgument);
  CHECK(live->project("C/X/DQs").status.code == Code::kInvalidArgument);       // one card
  CHECK(live->project("C/X/DQsQsJh").status.code == Code::kInvalidArgument);   // a card twice
  CHECK(live->project("C/Z/DQsJh2h").status.code != Code::kOk);                // no such action
  CHECK(live->project(kFlop + "/B9999").status.code == Code::kNotFound);       // no such postflop action
  ProjectQuery bad;
  bad.path = kFlop;
  bad.tree_json = R"({"kind":"sizes","sizes":{"flop":[{"role":"OOP","bet":"x7"}]}})";
  CHECK(live->project(bad).status.code == Code::kInvalidArgument);
}

TEST(mc11_project_round_trip_and_exact_solve) {
  const Blueprint& bp = blueprint();
  if (bp.file.empty()) {
    CHECK(false);
    return;
  }
  Status st;
  SolRef sol(solution_open(bp.file.string(), kLoadBrowseOnly, st));
  CHECK(bool(sol));
  if (!sol) return;
  const Projection p = sol->project(kFlop);
  CHECK(p.status.ok());
  if (!p.status.ok()) return;
  // An opened file's projection names the file's solution id.
  const SolutionProbe probe = probe_solution(bp.file.string());
  const json df = json::parse(p.derived_from_json);
  CHECK(!probe.solution_id.empty() && df["solution_id"] == probe.solution_id);

  // Every node of the projected spot's tree translates to the blueprint and back, and is the same node there
  // (kind, pot, action tokens): the trees agree node for node (mc10.md §6), through the translation.
  const TreeDescription d = describe_tree(p.spot_json, "-", -1);
  CHECK(d.status.ok() && d.outline.nodes.size() > 20);
  int checked = 0;
  for (const OutlineNode& n : d.outline.nodes) {
    const std::string ep = concrete(n.path);
    const PathTranslation b = to_blueprint_path(p.derived_from_json, ep, {});
    CHECK(b.status.ok());
    CHECK(b.path == (ep == "-" ? kFlop : kFlop + "/" + ep));
    const PathTranslation back = to_projected_path(p.derived_from_json, b.path, {});
    CHECK(back.status.ok() && back.path == ep);
    const NavResult r = nav(*sol.p, b.path, 0);
    CHECK(r.status.ok());
    if (!r.status.ok()) continue;
    CHECK(r.node.header.kind == n.kind);
    CHECK(r.node.header.pot == n.pot);
    if (n.kind == NodeKind::kDecision) {
      CHECK(r.node.header.actions.size() == n.actions.size());
      for (size_t a = 0; a < n.actions.size() && a < r.node.header.actions.size(); ++a)
        CHECK(r.node.header.actions[a].token == n.actions[a].token);
      // The blueprint's actor is the projection's seat (BB = seat 0 = OOP, SB = seat 1 = IP).
      CHECK(r.node.header.actor == p.seats[size_t(n.actor)]);
    }
    ++checked;
  }
  CHECK(checked == int(d.outline.nodes.size()));

  // Solve the projection exactly with derived_from as an engine option: the provenance and the saved file carry it.
  Status cs;
  JobRef hu(job_create("hu_postflop", cs));
  CHECK(bool(hu));
  if (!hu) return;
  EngineOptions eo{"hu_postflop", 2, Performance::kBalanced,
                   R"({"backend":"cpu","derived_from":)" + p.derived_from_json + "}"};
  CHECK(hu->build(p.spot_json, eo).ok());
  CHECK(wait_for(*hu.p, JobState::kReady).state == JobState::kReady);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 1;  // the solve's numbers are not compared
  hu->go(t);
  CHECK(wait_for(*hu.p, JobState::kFinished).state == JobState::kFinished);
  SolRef ex(hu->solution());
  const json prov = json::parse(ex->provenance_json());
  CHECK(prov.contains("derived_from") && prov["derived_from"]["path"] == kFlop);
  const fs::path exf = scratch("exact.gsol");
  // A Lean save (strategies only): the provenance is the header's, and a Standard save's value sections are
  // most of the test's time.
  CHECK(hu->save(exf.string(), SaveMode::kLean).status.ok());
  const json hdr = json::parse(probe_solution(exf.string()).header_json);
  CHECK(hdr["provenance"]["derived_from"] == df);
  SolRef opened(solution_open(exf.string(), kLoadBrowseOnly, st));
  CHECK(bool(opened));
  if (!opened) return;
  const json oprov = json::parse(opened->provenance_json());
  CHECK(oprov["derived_from"] == df);
  // Compare Nodes across the two solutions: the same node on each side (pot, actions), by translated paths.
  for (const std::string& ep : {std::string("-"), std::string("X"), std::string("X/X/D3c")}) {
    const NavResult e = nav(*opened.p, ep, 0);
    const PathTranslation b = to_blueprint_path(oprov["derived_from"].dump(), ep, {});
    const NavResult r = nav(*sol.p, b.path, 0);
    CHECK(e.status.ok() && r.status.ok());
    CHECK(e.node.header.pot == r.node.header.pot);
    CHECK(e.node.header.actions.size() == r.node.header.actions.size());
  }
  // A malformed derived_from option fails the build.
  JobRef hu2(job_create("hu_postflop", cs));
  EngineOptions bad{"hu_postflop", 2, Performance::kBalanced, R"({"backend":"cpu","derived_from":7})"};
  CHECK(hu2->build(p.spot_json, bad).ok());  // accepted; the worker fails it
  CHECK(wait_for(*hu2.p, JobState::kReady).state == JobState::kFailed);
  // Review fix: null is "not given", as for every engine option (spot::parse_engine_json): the build succeeds and
  // provenance has no derived_from; the same on the stub engine.
  for (const char* engine : {"hu_postflop", "hu_postflop_stub"}) {
    JobRef hu3(job_create(engine, cs));
    CHECK(bool(hu3));
    if (!hu3) continue;
    EngineOptions none{engine, 2, Performance::kBalanced, R"({"backend":"cpu","derived_from":null})"};
    CHECK(hu3->build(p.spot_json, none).ok());
    const Progress pr = wait_for(*hu3.p, JobState::kReady);
    if (pr.state != JobState::kReady) std::fprintf(stderr, "  %s: %s\n", engine, pr.error.message.c_str());
    CHECK(pr.state == JobState::kReady);
    if (pr.state != JobState::kReady) continue;
    SolRef s3(hu3->solution());
    CHECK(!json::parse(s3->provenance_json()).contains("derived_from"));
  }
}

// Review fix: at a heads-up flop root without a tree.postflop entry (the case ProjectQuery::tree_json is for), a node
// below the flop is checked and named against the chosen tree; the blueprint's walk cannot reach it.
TEST(mc11_project_chosen_tree_without_postflop) {
  json s = json::parse(spot());
  s["tree"]["postflop"][0]["when"]["pot_type"] = {"srp", "3bp", "4bp"};  // the limped pot C/X has no postflop
  JobRef job;
  CHECK(run_blueprint(job, s.dump(), 1));
  if (!job) return;
  SolRef live(job->solution());
  CHECK(live->project(kFlop + "/X").status.code == Code::kUnsupported);  // no tree at the root, none given
  ProjectQuery q;
  q.tree_json = R"({"kind":"sizes","syntax":"pio","sizes":{"flop":[{"role":"OOP","bet":"33","raise":""},)"
                R"({"role":"IP","bet":"33","raise":""}],"turn":[{"role":"OOP","bet":"75","raise":""},)"
                R"({"role":"IP","bet":"75","raise":""}],"river":[{"role":"OOP","bet":"75","raise":""},)"
                R"({"role":"IP","bet":"75","raise":""}]}})";
  q.path = kFlop;
  const Projection root = live->project(q);
  CHECK(root.status.ok() && root.projected_path == "-");
  if (!root.status.ok()) return;
  q.path = "C/X/D2hJhQs/X/X/D3c";
  const Projection p = live->project(q);
  if (!p.status.ok()) std::fprintf(stderr, "  project: %s\n", p.status.message.c_str());
  CHECK(p.status.ok() && p.root_path == kFlop && p.projected_path == "X/X/D3c" && p.spot_json == root.spot_json);
  q.path = "C/X/DQsJh2h/BB:X/SB:X/D3c/BB:X";  // seat prefixes
  CHECK(live->project(q).projected_path == "X/X/D3c/X");
  q.path = kFlop + "/B9999";
  CHECK(live->project(q).status.code == Code::kNotFound);
  q.path = kFlop + "/X/X/DQs";  // a board card
  CHECK(!live->project(q).status.ok());
}

TEST(mc11_path_translation) {
  const std::string df = R"({"kind":"hu_flop_projection","path":"C/X/DQsJh2h","root":"C/X","board":"QsJh2h",)"
                         R"("translation":{"prefix":"C/X/DQsJh2h","suit_map":[0,1,2,3]}})";
  auto fwd = [&](const std::string& p, const U8Vec& m = {}) { return to_projected_path(df, p, m); };
  auto back = [&](const std::string& p, const U8Vec& m = {}) { return to_blueprint_path(df, p, m); };
  CHECK(fwd("C/X/DQsJh2h").path == "-");
  CHECK(fwd("C/X/D2hJhQs/X/B100/C/D3c").path == "X/B100/C/D3c");  // any flop card order
  CHECK(fwd("SB:C/BB:X/DQsJh2h/BB:X/SB:X/D3c").path == "X/X/D3c");  // seat prefixes dropped
  CHECK(back("-").path == "C/X/DQsJh2h");
  CHECK(back("X/B100/C/D3c/X").path == "C/X/DQsJh2h/X/B100/C/D3c/X");
  CHECK(fwd("C/X").status.code == Code::kNotFound);                 // above the flop decision
  CHECK(fwd("R300/C/DQsJh2h").status.code == Code::kNotFound);      // another line
  CHECK(fwd("C/X/DKsJh2h").status.code == Code::kNotFound);         // another flop
  CHECK(fwd("C/X/DQsJh").status.code == Code::kInvalidArgument);    // two cards
  CHECK(fwd("C/X/DQsJh2h/X//X").status.code == Code::kInvalidArgument);
  CHECK(to_projected_path("{", "C/X/DQsJh2h", {}).status.code == Code::kInvalidArgument);
  CHECK(to_projected_path(R"({"path":"C/X"})", "C/X/DQsJh2h", {}).status.code == Code::kInvalidArgument);
  CHECK(fwd("C/X/DQsJh2h", {0, 1, 2}).status.code == Code::kInvalidArgument);
  CHECK(fwd("C/X/DQsJh2h", {0, 0, 2, 3}).status.code == Code::kInvalidArgument);

  // An isomorphic flop of the same line: carried onto the projection's flop by a suit permutation (d -> s,
  // c -> h; the free suits h, s -> c, d), so its turn 3c is the projection's 3h; and back with that map.
  const PathTranslation iso = fwd("C/X/DQdJc2c/X/X/D3c/X/X/D4h");
  CHECK(iso.status.ok() && iso.path == "X/X/D3h/X/X/D4c");
  // With an explicit map (blueprint suit -> projected suit) the map is applied as given.
  const U8Vec swap_hs{0, 1, 3, 2};  // h <-> s: the projected spot's board would be QhJs2s
  CHECK(fwd("C/X/DQsJh2h/X/X/D3h", swap_hs).path == "X/X/D3s");
  CHECK(back("X/X/D3s", swap_hs).path == "C/X/DQsJh2h/X/X/D3h");
  // derived_from's own suit map is the default.
  const std::string df2 = R"({"path":"C/X/DQsJh2h","translation":{"suit_map":[0,1,3,2]}})";
  CHECK(to_projected_path(df2, "C/X/DQsJh2h/X/X/D3h", {}).path == "X/X/D3s");
  CHECK(to_blueprint_path(df2, "X/X/D3s", {}).path == "C/X/DQsJh2h/X/X/D3h");
  // Round trips over every turn and river card under a non-trivial map.
  const U8Vec m{2, 0, 3, 1};
  for (int t = 0; t < 52; ++t)
    for (int r = 0; r < 52; r += 7) {
      const std::string bp = "C/X/DQsJh2h/X/X/D" + gs::card_string(gs::Card(t)) + "/X/X/D" + gs::card_string(gs::Card(r));
      const PathTranslation a = fwd(bp, m);
      CHECK(a.status.ok());
      CHECK(back(a.path, m).path == bp);
    }
}

TEST(mc11_spot_suit_map) {
  JobRef job;
  CHECK(run_blueprint(job));
  if (!job) return;
  SolRef live(job->solution());
  const Projection p = live->project(kFlop);
  CHECK(p.status.ok());
  if (!p.status.ok()) return;
  // The same spot with suits permuted (c <-> h, d <-> s): equal keys, and the map carries board and ranges over.
  const std::array<uint8_t, 4> sigma{2, 3, 0, 1};
  json s = json::parse(p.spot_json);
  std::string board;
  const std::vector<gs::Card> board0 = *gs::parse_cards(s["start"]["board"].get<std::string>());
  for (const gs::Card c : board0)
    board += gs::card_string(gs::make_card(gs::rank_of(c), sigma[size_t(gs::suit_of(c))]));
  s["start"]["board"] = board;
  std::array<std::vector<float>, 2> orig;
  for (int k = 0; k < 2; ++k) {
    orig[size_t(k)] = range_weights(s["seats"][size_t(k)]["range"].get<std::string>());
    FloatVec w(size_t(gs::kNumCombos), 0.f);
    for (int c = 0; c < gs::kNumCombos; ++c) {
      const gs::Hole h = gs::combo_hole(c);
      const int pc = gs::combo_index(gs::make_card(gs::rank_of(h.c1), sigma[size_t(gs::suit_of(h.c1))]),
                                     gs::make_card(gs::rank_of(h.c2), sigma[size_t(gs::suit_of(h.c2))]));
      w[size_t(pc)] = orig[size_t(k)][size_t(c)];
    }
    s["seats"][size_t(k)]["range"] = format_range(w);
  }
  const std::string permuted = s.dump();
  const SuitMap m = spot_suit_map(p.spot_json, permuted);
  CHECK(m.status.ok() && m.map.size() == 4);
  if (!m.status.ok()) return;
  // The map is an isomorphism of the two spots (the board's free suits may go either way).
  gs::CardMask mapped = 0;
  for (const gs::Card c : board0) mapped |= gs::card_bit(gs::make_card(gs::rank_of(c), m.map[size_t(gs::suit_of(c))]));
  CHECK(mapped == gs::mask_of(*gs::parse_cards(board)));
  for (int k = 0; k < 2; ++k) {
    const std::vector<float> w = range_weights(json::parse(permuted)["seats"][size_t(k)]["range"].get<std::string>());
    int bad = 0;
    for (int c = 0; c < gs::kNumCombos; ++c) {
      const gs::Hole h = gs::combo_hole(c);
      const int pc = gs::combo_index(gs::make_card(gs::rank_of(h.c1), m.map[size_t(gs::suit_of(h.c1))]),
                                     gs::make_card(gs::rank_of(h.c2), m.map[size_t(gs::suit_of(h.c2))]));
      if (w[size_t(pc)] != orig[size_t(k)][size_t(c)]) ++bad;
    }
    CHECK(bad == 0);
  }
  // Translating with it lands on the permuted spot's cards; another spot is refused.
  const PathTranslation t = to_projected_path(p.derived_from_json, kFlop + "/X/X/D3c", m.map);
  CHECK(t.status.ok() && t.path == "X/X/D" + gs::card_string(gs::make_card(1, m.map[0])));
  const Projection other = live->project("C/X/DKsJh2h");
  CHECK(other.status.ok());
  CHECK(spot_suit_map(p.spot_json, other.spot_json).status.code == Code::kInvalidArgument);
  CHECK(spot_suit_map("{}", p.spot_json).status.code == Code::kInvalidArgument);
}

// The abstract strategy the evaluation lifts is the one NodeView serves: per combo, its bucket's row, at flop, turn
// and river nodes.
TEST(mc11_abstract_policy_matches_node_view) {
  const Blueprint& bp = blueprint();
  if (bp.file.empty()) {
    CHECK(false);
    return;
  }
  Status st;
  std::unique_ptr<gs::session::SolveBackend> b = gs::mccfr_engine::open_preflop_solution(bp.file.string(), st);
  CHECK(b != nullptr);
  if (!b) return;
  const std::shared_ptr<const gs::session::AbstractRootPolicy> pol = b->abstract_policy(kFlop, st);
  CHECK(pol != nullptr && st.ok());
  if (!pol) return;
  CHECK(pol->buckets == (std::array<uint32_t, 3>{8, 8, 8}));
  CHECK(pol->fingerprint == "synthetic:mod:8,8,8");
  const Projection proj = b->project(ProjectQuery{kFlop, ""});
  CHECK(proj.status.ok());
  // Paths with their template node ids: walk the template by action tokens.
  const gs::ActionTree& t = *pol->tree;
  struct Case {
    std::string path;
    std::vector<int> actions;  // child indices from the template root; -1 = the chance node's child
    std::string board;
  };
  const std::vector<Case> cases = {{"", {}, "QsJh2h"},
                                   {"/X/X/D3c", {0, 0, -1}, "QsJh2h3c"},
                                   {"/X/X/D3c/X/X/D4d", {0, 0, -1, 0, 0, -1}, "QsJh2h3c4d"}};
  for (const Case& c : cases) {
    uint32_t n = 0;
    for (int a : c.actions) n = t.children(n)[size_t(a < 0 ? 0 : a)];
    CHECK(t.node(n).kind == gs::NodeKind::kDecision);
    NodeQuery q;
    q.path = kFlop + c.path;
    q.fields = kStrategy;
    const NodeView v = b->node(q);
    CHECK(v.status.ok());
    if (!v.status.ok()) continue;
    const auto cards = *gs::parse_cards(c.board);
    std::vector<uint16_t> bk(static_cast<size_t>(gs::kNumCombos));
    pol->board_buckets(std::span<const gs::Card>(cards.data(), cards.size()), bk);
    const int k = t.node(n).num_children;
    CHECK(v.header.actions.size() == size_t(k));
    int bad = 0, seen = 0;
    for (int cb = 0; cb < gs::kNumCombos; ++cb) {
      CHECK((bk[size_t(cb)] == 0xFFFF) == (v.bucket[size_t(cb)] == 0xFFFF));
      if (bk[size_t(cb)] == 0xFFFF) continue;
      CHECK(bk[size_t(cb)] == v.bucket[size_t(cb)]);
      // NodeView zeroes the strategy of combos the actor does not hold (present); the policy has every bucket.
      if (!v.present[size_t(v.header.actor) * gs::kNumCombos + size_t(cb)]) continue;
      const float* row = pol->row(n, bk[size_t(cb)]);
      for (int a = 0; a < k; ++a)
        if (std::abs(row[a] - v.strategy[size_t(a) * gs::kNumCombos + size_t(cb)]) > 1e-6f) ++bad;
      ++seen;
    }
    if (bad != 0 || seen <= 300) std::fprintf(stderr, "  %s: %d of %d combos differ\n", c.path.c_str(), bad, seen);
    CHECK(bad == 0 && seen > 300);
  }
  // A preflop path has no abstract strategy; nor has a solution without postflop.
  CHECK(b->abstract_policy(kRoot, st) == nullptr && !st.ok());
}

TEST(mc11_evaluate_flop_tiny) {
  const Blueprint& bp = blueprint();
  if (bp.file.empty()) {
    CHECK(false);
    return;
  }
  Status st;
  SolRef sol(solution_open(bp.file.string(), kLoadBrowseOnly, st));
  CHECK(bool(sol));
  if (!sol) return;
  FlopEvalQuery q;
  q.path = kFlop;
  q.target_pct = 2.0;
  q.max_iterations = 10;  // a short exact solve: its accuracy is not under test (a trace of a few points)
  q.threads = 4;
  q.t2_sizes = "25";  // one size more for the responder: a richer tree, at half the cost of two
  const FlopEval e = sol->evaluate_flop(q);
  CHECK(e.status.ok());
  if (!e.status.ok()) {
    std::fprintf(stderr, "  evaluate_flop: %s\n", e.status.message.c_str());
    return;
  }
  const json r = json::parse(e.report_json);
  CHECK(r["schema"] == "gs.flop_eval/1");
  CHECK(r["source"]["path"] == kFlop);
  const json& ex = r["exact"];
  const json& t1 = r["t1"];
  std::fprintf(stderr, "  exact %.3f %% pot after %d iterations; T1 %.3f %% pot, gains %.3f / %.3f, L1 %.3f\n",
               ex["exploitability_pct"].get<double>(), ex["iterations"].get<int>(),
               t1["exploitability_pct"].get<double>(), t1["gain_pct"][0].get<double>(),
               t1["gain_pct"][1].get<double>(), t1["l1"]["all"].get<double>());
  CHECK(ex["iterations"].get<int>() >= 1 && ex["iterations"].get<int>() <= int(q.max_iterations));
  // Review fix: the trace is [iteration, seconds, pct] (gui_contracts.md §4.16), in order, ending at the reported
  // exploitability.
  CHECK(ex["trace"].is_array() && ex["trace"].size() >= 2);
  double last_it = -1, last_s = -1;
  for (const json& pt : ex["trace"]) {
    CHECK(pt.is_array() && pt.size() == 3);
    if (!pt.is_array() || pt.size() != 3) break;
    CHECK(pt[0].get<double>() > last_it && pt[1].get<double>() >= last_s && pt[2].get<double>() >= 0);
    last_it = pt[0].get<double>();
    last_s = pt[1].get<double>();
  }
  CHECK(last_it == ex["iterations"].get<double>());
  CHECK(last_s <= ex["solve_s"].get<double>() + 1e-9);
  if (ex["trace"].is_array() && !ex["trace"].empty() && ex["trace"].back().size() == 3)
    CHECK_NEAR(ex["trace"].back()[2].get<double>(), ex["exploitability_pct"].get<double>(),
               1e-6 * (1 + ex["exploitability_pct"].get<double>()));
  // Suit isomorphism was asked for and the (synthetic) buckets allow it.
  CHECK(r["projection"]["isomorphism"] == true && r["projection"]["isomorphism_requested"] == true);
  CHECK(r["projection"]["buckets_suit_invariant"] == true && !r["projection"].contains("isomorphism_note"));
  CHECK(e.exact_exploitability_pct == ex["exploitability_pct"].get<double>());
  CHECK(e.blueprint_exploitability_pct == t1["exploitability_pct"].get<double>());
  // A 4-round blueprint over 8 buckets is far from the exact solve.
  CHECK(t1["exploitability_pct"].get<double>() > ex["exploitability_pct"].get<double>());
  // No rake: exploitability = (br0 + br1) / 2 = (gain0 + gain1) / 2, values zero-sum, gains >= 0.
  const double g0 = t1["gain_chips"][0].get<double>(), g1 = t1["gain_chips"][1].get<double>();
  CHECK(g0 > -1e-6 && g1 > -1e-6);
  CHECK_NEAR(t1["exploitability_chips"].get<double>(), (g0 + g1) / 2, 1e-4 * (1 + std::abs(g0 + g1)));
  CHECK_NEAR(t1["value"][0].get<double>() + t1["value"][1].get<double>(), 0.0, 1e-3);
  // The blueprint's best responses are at least the exact solve's value (up to the exact solve's own error).
  const double exc = ex["exploitability_chips"].get<double>();
  for (int p = 0; p < 2; ++p)
    CHECK(t1["br"][size_t(p)].get<double>() >= ex["value"][size_t(p)].get<double>() - 2 * exc - 1e-6);
  for (const char* st2 : {"flop", "turn", "river", "all"}) {
    CHECK(t1["l1"].contains(st2));
    const double l = t1["l1"][st2].get<double>();
    CHECK(l >= 0 && l <= 2);
  }
  // T3: per class; the weighted mean difference is the game-value difference.
  const double bb = 100;
  const json& t3 = r["t3"]["seats"];
  CHECK(t3.size() == 2);
  for (int p = 0; p < 2; ++p) {
    CHECK(t3[size_t(p)]["classes"].size() > 100);
    const double gv = (t1["game_value"][size_t(p)].get<double>() - ex["game_value"][size_t(p)].get<double>()) / bb;
    CHECK_NEAR(t3[size_t(p)]["mean_diff_bb"].get<double>(), gv, 1e-4 * (1 + std::abs(gv)));
    CHECK(t3[size_t(p)]["mean_abs_diff_bb"].get<double>() >= std::abs(gv) - 1e-9);
  }
  // T2: a richer best responder never does worse than T1's (its tree holds the blueprint's sizes too).
  const json& t2 = r["t2"];
  CHECK(t2.is_object() && !t2.contains("error"));
  if (t2.contains("br")) {
    for (int p = 0; p < 2; ++p) {
      CHECK(t2["br"][size_t(p)].get<double>() >= t1["br"][size_t(p)].get<double>() - 1e-3);
      CHECK(t2["gain_vs_t1_pct"][size_t(p)].get<double>() >= -1e-3);
      CHECK(t2["nodes"][size_t(p)].get<int>() > int(r["projection"]["nodes"].get<int>()));
      CHECK(t2["not_extended"][size_t(p)].is_array() && t2["not_extended"][size_t(p)].empty());
    }
    // Review fix: the exact solver is released before T2's richer ones, so the peak is the largest arena, not a sum.
    const uint64_t ex_b = r["projection"]["memory_bytes"].get<uint64_t>();
    const uint64_t r0 = t2["memory_bytes"][0].get<uint64_t>(), r1 = t2["memory_bytes"][1].get<uint64_t>();
    CHECK(r0 > 0 && r1 > 0);
    CHECK(r["peak_memory_bytes"].get<uint64_t>() == std::max({ex_b, r0, r1}));
    std::fprintf(stderr, "  T2 +%.3f / +%.3f %% pot over T1, unmapped %d / %d\n",
                 t2["gain_vs_t1_pct"][0].get<double>(), t2["gain_vs_t1_pct"][1].get<double>(),
                 t2["unmapped_decisions"][0].get<int>(), t2["unmapped_decisions"][1].get<int>());
  }

  // The lifted strategy does not depend on suit isomorphism: the same T1 numbers without it (the exact solve
  // is a different run; only its own numbers move: here none at all, a target above any exploitability stops
  // it before its first iteration, as T1 reads no exact iteration).
  FlopEvalQuery qn = q;
  qn.isomorphism = false;
  qn.target_pct = 1e9;
  qn.t2_sizes.clear();
  const FlopEval en = sol->evaluate_flop(qn);
  CHECK(en.status.ok());
  if (en.status.ok()) {
    const json rn = json::parse(en.report_json);
    CHECK(rn["t2"].is_null());
    CHECK(rn["projection"]["isomorphism"] == false && rn["projection"]["buckets_suit_invariant"].is_null());
    CHECK(rn["peak_memory_bytes"] == rn["projection"]["memory_bytes"]);
    const double a = t1["exploitability_chips"].get<double>(), b2 = rn["t1"]["exploitability_chips"].get<double>();
    CHECK_NEAR(a, b2, 1e-4 * std::abs(a));
    for (int p = 0; p < 2; ++p)
      CHECK_NEAR(t1["br"][size_t(p)].get<double>(), rn["t1"]["br"][size_t(p)].get<double>(),
                 1e-4 * (1 + std::abs(t1["br"][size_t(p)].get<double>())));
  }

  // Errors: a preflop path, a node below the flop decision, a solution without postflop.
  FlopEvalQuery qe = q;
  qe.path = kRoot;
  CHECK(sol->evaluate_flop(qe).status.code == Code::kInvalidArgument);
  qe.path = kFlop + "/X";
  CHECK(sol->evaluate_flop(qe).status.code == Code::kInvalidArgument);
}

// Review fix (preflop_scope.md §5.6: isomorphism only with a suit-invariant bucket map): evaluate_flop checks the
// suit swaps the exact engine will use against the bucket map and solves every board when one fails. A bucket map
// that depends on the clubs (not suit-invariant) turns isomorphism off; T1 then equals the run without it.
TEST(mc11_evaluate_flop_iso_needs_invariant_buckets) {
  const Blueprint& bp = blueprint();
  if (bp.file.empty()) {
    CHECK(false);
    return;
  }
  Status st;
  std::unique_ptr<gs::session::SolveBackend> b = gs::mccfr_engine::open_preflop_solution(bp.file.string(), st);
  CHECK(b != nullptr);
  if (!b) return;
  const std::shared_ptr<const gs::session::AbstractRootPolicy> pol = b->abstract_policy(kFlop, st);
  const Projection proj = b->project(ProjectQuery{kFlop, ""});
  CHECK(pol != nullptr && proj.status.ok());
  if (!pol || !proj.status.ok()) return;
  gs::session::AbstractRootPolicy skewed = *pol;
  skewed.board_buckets = [base = pol->board_buckets, n = pol->buckets](std::span<const gs::Card> board,
                                                                      std::span<uint16_t> out) {
    base(board, out);
    const uint32_t nb = n[board.size() - 3];
    for (int c = 0; c < gs::kNumCombos; ++c)
      if (out[size_t(c)] != 0xFFFF && gs::suit_of(gs::combo_hole(c).c1) == 0)  // a club as the first card
        out[size_t(c)] = uint16_t((out[size_t(c)] + 1) % nb);
  };
  FlopEvalQuery q;
  q.path = kFlop;
  q.target_pct = 1e9;  // no exact iterations: only the projection's flags, its arena and T1 are compared
  q.threads = 4;
  q.t2_sizes.clear();
  auto run = [&](const gs::session::AbstractRootPolicy& p, bool iso) {
    FlopEvalQuery qq = q;
    qq.isomorphism = iso;
    return json::parse(gs::api::detail::evaluate_flop(proj, p, qq).report_json);
  };
  const json good = run(*pol, true);
  CHECK(good["projection"]["isomorphism"] == true && good["projection"]["buckets_suit_invariant"] == true);
  const json bad = run(skewed, true);
  CHECK(bad["projection"]["isomorphism"] == false && bad["projection"]["isomorphism_requested"] == true);
  CHECK(bad["projection"]["buckets_suit_invariant"] == false);
  CHECK(bad["projection"].value("isomorphism_note", "").find("not invariant") != std::string::npos);
  // Isomorphism was in effect for the invariant map (a smaller arena) and not for the skewed one.
  CHECK(good["projection"]["memory_bytes"].get<uint64_t>() < bad["projection"]["memory_bytes"].get<uint64_t>());
  const json off = run(skewed, false);
  CHECK(off["projection"]["isomorphism"] == false && off["projection"]["buckets_suit_invariant"].is_null());
  const double a = bad["t1"]["exploitability_chips"].get<double>(), c = off["t1"]["exploitability_chips"].get<double>();
  CHECK_NEAR(a, c, 1e-6 * (1 + std::abs(a)));
  // The skewed map is a different blueprint strategy: its T1 differs from the invariant one's.
  CHECK(std::abs(a - good["t1"]["exploitability_chips"].get<double>()) > 1e-6 * (1 + std::abs(a)));
}

TEST(mc11_t2_helpers) {
  using gs::api::detail::pseudo_harmonic_low;
  // Ganzfried & Sandholm 2013: f_A(x) = (B - x)(1 + A) / ((B - A)(1 + x)); 1 at A, 0 at B, and the midpoint of
  // pot-relative sizes maps to the smaller size more often than linear interpolation would say.
  CHECK_NEAR(pseudo_harmonic_low(0.5, 1.0, 0.5), 1.0, 1e-12);
  CHECK_NEAR(pseudo_harmonic_low(0.5, 1.0, 1.0), 0.0, 1e-12);
  CHECK_NEAR(pseudo_harmonic_low(0.5, 1.0, 0.75), (0.25 * 1.5) / (0.5 * 1.75), 1e-12);
  // richer_spot adds the sizes to one seat on every street, in the tree's own syntax, without duplicates.
  const std::string s =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":100,"sb":50,"chip_unit":1},)"
      R"("seats":[{"id":"BB","stack":1900,"committed":100,"range":"22+,A2s+,A2o+"},)"
      R"({"id":"SB","stack":1900,"committed":100,"range":"22+,K2s+,K2o+"}],)"
      R"("start":{"street":"flop","board":"QsJh2h","pot":200},"tree":{"kind":"sizes","syntax":"engine","sizes":{)"
      R"("flop":[{"seat":"BB","bet":"50%","raise":"3x"},{"seat":"SB","bet":"50%","raise":"3x"}],)"
      R"("turn":[{"seat":"BB","bet":"75%","raise":"3x"},{"seat":"SB","bet":"75%","raise":"3x"}],)"
      R"("river":[{"seat":"BB","bet":"75%","raise":"3x"},{"seat":"SB","bet":"75%","raise":"3x"}]}}})";
  const json r = json::parse(gs::api::detail::richer_spot(s, 1, "25,50,100"));
  CHECK(r["tree"]["sizes"]["flop"][1]["bet"] == "50%,25%,100%");
  CHECK(r["tree"]["sizes"]["turn"][1]["bet"] == "75%,25%,50%,100%");
  CHECK(r["tree"]["sizes"]["flop"][0]["bet"] == "50%");  // the other seat keeps its sizes
  const SpotCheck sc = check_spot(r.dump());
  for (const Diagnostic& d : sc.diagnostics) if (d.severity == 2) std::fprintf(stderr, "  %s: %s\n", d.pointer.c_str(), d.message.c_str());
  CHECK(sc.status.ok());
  bool threw = false;
  try {
    gs::api::detail::richer_spot(s, 0, "25,big");
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);

  // Review fix: the seat's other bet size lists get the sizes too: OOP's donk sizes and tree.edits' replace_sizes
  // (split per seat when for both; a node-scope edit goes to the seat acting there). What stays is reported.
  json s2 = json::parse(s);
  s2["tree"]["sizes"]["donk"] = {{"turn", "33%"}, {"river", "none"}};
  s2["tree"]["one_size_after_raise"] = {{"bet", "50%"}, {"raise", "3x"}};
  s2["tree"]["edits"] = json::array(
      {{{"op", "replace_sizes"}, {"at", "X/X/D*"}, {"bet", "40%"}, {"streets", {"turn"}}},
       {{"op", "replace_sizes"}, {"at", "X"}, {"bet", "60%"}, {"scope", "node"}},
       {{"op", "replace_sizes"}, {"at", "-"}, {"bet", "20%"}, {"seat", "SB"}}});
  const SpotCheck c2 = check_spot(s2.dump());
  for (const Diagnostic& d : c2.diagnostics) if (d.severity == 2) std::fprintf(stderr, "  s2 %s: %s\n", d.pointer.c_str(), d.message.c_str());
  CHECK(c2.status.ok());
  std::vector<std::string> kept;
  const json ip = json::parse(gs::api::detail::richer_spot(s2.dump(), 1, "25,50,100", &kept));
  CHECK(ip["tree"]["sizes"]["donk"]["turn"] == "33%");  // IP has no donk bets
  const json& ie = ip["tree"]["edits"];
  CHECK(ie.size() == 4);
  if (ie.size() == 4) {
    CHECK(ie[0]["seat"] == "SB" && ie[0]["bet"] == "40%,25%,50%,100%" && ie[0]["streets"] == json({"turn"}));
    CHECK(ie[1]["seat"] == "BB" && ie[1]["bet"] == "40%" && ie[1]["at"] == "X/X/D*");
    CHECK(ie[2]["seat"] == "SB" && ie[2]["bet"] == "60%,25%,50%,100%" && ie[2]["scope"] == "node");  // IP acts at X
    CHECK(ie[3]["seat"] == "SB" && ie[3]["bet"] == "20%,25%,50%,100%");
  }
  CHECK(kept == std::vector<std::string>({"/tree/one_size_after_raise/bet"}));
  CHECK(check_spot(ip.dump()).status.ok());
  const json oop = json::parse(gs::api::detail::richer_spot(s2.dump(), 0, "25,50,100", &kept));
  CHECK(oop["tree"]["sizes"]["donk"]["turn"] == "33%,25%,50%,100%");
  CHECK(oop["tree"]["sizes"]["donk"]["river"] == "none");
  const json& oe = oop["tree"]["edits"];
  CHECK(oe.size() == 4);
  if (oe.size() == 4) {
    CHECK(oe[0]["seat"] == "BB" && oe[0]["bet"] == "40%,25%,50%,100%");
    CHECK(oe[1]["seat"] == "SB" && oe[1]["bet"] == "40%");
    CHECK(!oe[2].contains("seat") && oe[2]["bet"] == "60%");  // OOP does not act at X
    CHECK(oe[3]["seat"] == "SB" && oe[3]["bet"] == "20%");
  }
  CHECK(kept == std::vector<std::string>({"/tree/sizes/donk/river", "/tree/one_size_after_raise/bet"}));
  const SpotCheck c3 = check_spot(oop.dump());
  for (const Diagnostic& d : c3.diagnostics) if (d.severity == 2) std::fprintf(stderr, "  oop %s: %s\n", d.pointer.c_str(), d.message.c_str());
  CHECK(c3.status.ok());
  // The richer tree has more donk bets than the blueprint's: OOP's turn lead after calling IP's flop bet.
  auto turn_lead = [](const std::string& sp) -> size_t {
    const TreeDescription x = describe_tree(sp, "X", 0);
    if (!x.status.ok() || x.outline.nodes.empty()) return 0;
    std::string tok;
    for (const auto& a : x.outline.nodes[0].actions)
      if (tok.empty() && a.token[0] == 'B') tok = a.token;
    const TreeDescription t = describe_tree(sp, "X/" + tok + "/C/D*", 0);
    return t.status.ok() && !t.outline.nodes.empty() ? t.outline.nodes[0].actions.size() : 0;
  };
  const size_t lead_bp = turn_lead(s2.dump()), lead_rich = turn_lead(oop.dump());
  CHECK(lead_bp >= 2 && lead_rich > lead_bp);
}

// UA5: a blueprint with rake cap tiers projects its flop with the one cap the tiers give that pot (two seats dealt
// in, two at the flop), as a flat rake the heads-up engine takes; derived_from keeps the structure.
TEST(ua5_project_rake_cap_tiers) {
  json s = json::parse(spot());
  const json tiers = {{"by", "dealt"},
                      {"tiers", {{{"players_gte", 2}, {"cap", 50}}, {{"players_gte", 3}, {"cap", 80}}}}};
  s["game"]["rake"] = {{"pct", 5}, {"cap", 100}, {"no_flop_no_drop", true}, {"cap_tiers", tiers}};
  JobRef job;
  CHECK(run_blueprint(job, s.dump(), 1));
  if (!job) return;
  SolRef live(job->solution());
  const Projection p = live->project(kFlop);
  CHECK(p.status.ok());
  if (!p.status.ok()) {
    std::fprintf(stderr, "  project: %s\n", p.status.message.c_str());
    return;
  }
  const json ps = json::parse(p.spot_json);
  CHECK(ps["game"]["rake"]["pct"] == 5 && ps["game"]["rake"]["cap"] == 50);
  CHECK(!ps["game"]["rake"].contains("cap_tiers"));
  const json df = json::parse(p.derived_from_json);
  CHECK(df.contains("rake") && df["rake"]["cap_tiers"] == tiers && df["rake"]["cap"] == 100);
  // By players who saw the flop: two saw it, the same tier.
  s["game"]["rake"]["cap_tiers"]["by"] = "saw_flop";
  s["game"]["rake"]["cap_tiers"]["tiers"][0]["cap"] = 40;
  JobRef job2;
  CHECK(run_blueprint(job2, s.dump(), 1));
  if (!job2) return;
  SolRef live2(job2->solution());
  const Projection p2 = live2->project(kFlop);
  CHECK(p2.status.ok() && json::parse(p2.spot_json)["game"]["rake"]["cap"] == 40);
  // Without tiers, derived_from has no rake member (its keys change only with tiers).
  JobRef job3;
  CHECK(run_blueprint(job3, spot(), 1));
  if (!job3) return;
  SolRef live3(job3->solution());
  const Projection p3 = live3->project(kFlop);
  CHECK(p3.status.ok() && !json::parse(p3.derived_from_json).contains("rake"));
}
