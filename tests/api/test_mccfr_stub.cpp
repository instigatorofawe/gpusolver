// MC0 (docs/design/mccfr.md §9): the nlhe_mccfr_stub. Its public preflop tree must reproduce the tree-count
// goldens (tests/fixtures/mccfr/tree_counts.json, preflop_scope.md §2.3) and the preflop path vectors
// (tests/fixtures/path/preflop, gs.pathvectors/2), both written by the reference interpreter
// tools/mccfr/rules_tree.py; the facade serves it as an N-seat engine (C1 addendum, mccfr.md §7).
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include <nlohmann/json.hpp>

#include "../test_framework.hpp"
#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"

using namespace gs::api;
using nlohmann::json;

namespace {

std::string src(const std::string& rel) { return std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel; }
json read_json(const std::string& file) {
  std::ifstream f(file);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

// rules_tree.py case_spot: seats named by position, equal stacks unless stacks_bb, the profile's tree.
json case_spot(const json& golden, const json& c) {
  const int n = c["seats"].get<int>();
  const double bb = golden["game"]["bb"].get<double>();
  const auto names = stub::mc_position_names(n);
  json seats = json::array();
  for (int i = 0; i < n; ++i) {
    const double s = c.contains("stacks_bb") ? c["stacks_bb"][size_t(i)].get<double>() : c["stack_bb"].get<double>();
    seats.push_back({{"id", names[size_t(i)]}, {"stack", std::llround(s * bb)}});
  }
  json game = golden["game"];
  if (c.contains("game")) game.update(c["game"]);  // PL3r: e.g. {"limit": "pl"}
  if (c.contains("ante_bb"))
    game["ante"] = {{"mode", c.value("ante_mode", "each")}, {"amount", std::llround(c["ante_bb"].get<double>() * bb)}};
  json tree = golden["profiles"][c["profile"].get<std::string>()]["tree"];
  if (c.contains("max_postflop_players")) tree["max_postflop_players"] = c["max_postflop_players"];
  if (c.contains("capped_raises")) tree["capped_raises"] = c["capped_raises"];  // MC20a
  if (c.contains("open_limps")) tree["open_limps"] = c["open_limps"];  // MC21a
  if (c.contains("edits")) tree["edits"] = c["edits"];
  return {{"schema", "gs.spot/2"},
          {"game", game},
          {"seats", seats},
          {"start", {{"street", "preflop"}}},
          {"tree", tree}};
}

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

Progress wait_for(Job& j, JobState s, double seconds = 20) {
  const auto t0 = std::chrono::steady_clock::now();
  Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

}  // namespace

TEST(api_mccfr_stub_position_names) {
  CHECK(stub::mc_position_names(2) == (std::vector<std::string>{"BB", "SB"}));
  CHECK(stub::mc_position_names(3) == (std::vector<std::string>{"SB", "BB", "BTN"}));
  CHECK(stub::mc_position_names(6) == (std::vector<std::string>{"SB", "BB", "UTG", "HJ", "CO", "BTN"}));
  CHECK(stub::mc_position_names(9) ==
        (std::vector<std::string>{"SB", "BB", "UTG", "UTG+1", "UTG+2", "LJ", "HJ", "CO", "BTN"}));
  CHECK_EQ(stub::mc_position_names(10).size(), size_t(10));
}

// Every golden of preflop_scope.md §2.3 (and the semantics cases), counted by the stub's tree.
TEST(api_mccfr_stub_tree_counts) {
  const json golden = read_json(src("tests/fixtures/mccfr/tree_counts.json"));
  CHECK(golden["cases"].size() >= size_t(20));
  for (const json& c : golden["cases"]) {
    const stub::McTree t(stub::parse_mc_spot(case_spot(golden, c).dump()));
    const auto& k = t.counts();
    const json& e = c["expect"];
    const std::string name = c["name"].get<std::string>();
    auto eq = [&](const char* key, int64_t got) {
      if (e.contains(key) && e[key].get<int64_t>() != got) {
        CHECK(e[key].get<int64_t>() == got);
        std::cerr << "    " << name << " " << key << ": stub " << got << ", golden " << e[key] << "\n";
      }
    };
    eq("decision_nodes", k.decisions);
    eq("actions", k.actions);
    eq("infosets", k.decisions * 169);
    eq("infoset_actions", k.actions * 169);
    eq("fold_terminals", k.fold_terminals);
    eq("allin_terminals", k.allin_terminals);
    eq("flop_roots", k.flop_roots);
    if (e.contains("allin_terminals_by_players"))
      for (const auto& [players, count] : e["allin_terminals_by_players"].items()) {
        const int64_t got = k.allin_by_players[size_t(std::stoi(players))];
        if (count.get<int64_t>() != got) {
          CHECK(count.get<int64_t>() == got);
          std::cerr << "    " << name << " all-in terminals with " << players << " players: stub " << got << "\n";
        }
      }
  }
}

// Every node of every preflop path vector: same kind, actor, actions, pot, commitments and stacks.
TEST(api_mccfr_stub_path_vectors) {
  int files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(src("tests/fixtures/path/preflop"))) {
    if (entry.path().extension() != ".json") continue;
    const json doc = read_json(entry.path().string());
    CHECK(doc["schema"] == "gs.pathvectors/2");
    ++files;
    const stub::McTree t(stub::parse_mc_spot(doc["spot"].dump()));
    CHECK_EQ(t.nodes().size(), doc["nodes"].size());
    for (const json& v : doc["nodes"]) {
      Status st;
      const auto ids = t.walk(v["path"].get<std::string>(), st);
      if (ids.empty()) {
        CHECK(st.ok());
        std::cerr << "    " << entry.path().filename() << " " << v["path"] << ": " << st.message << "\n";
        continue;
      }
      const stub::McNode& nd = t.node(ids.back());
      const std::string kind = v["kind"].get<std::string>();
      const char want = nd.kind == stub::McKind::kDecision ? 'N'
                        : nd.kind == stub::McKind::kFold   ? 'F'
                        : nd.kind == stub::McKind::kShowdown ? 'S'
                                                             : 'D';
      CHECK(kind[0] == want);
      CHECK(nd.path == v["path"].get<std::string>());
      CHECK_EQ(nd.pot(), v["pot"].get<int64_t>());
      for (size_t s = 0; s < nd.commit.size(); ++s) {
        CHECK_EQ(nd.commit[s] + nd.dead[s], v["committed"][s].get<int64_t>());
        CHECK_EQ(nd.behind[s], v["stacks"][s].get<int64_t>());
        CHECK_EQ(int(!nd.folded[s]), v["live"][s].get<int>());
      }
      if (want == 'N') {
        CHECK_EQ(nd.actor, v["actor"].get<int>());
        CHECK_EQ(nd.actions.size(), v["actions"].size());
        for (size_t a = 0; a < nd.actions.size() && a < v["actions"].size(); ++a)
          CHECK(nd.actions[a].token == v["actions"][a].get<std::string>());
      }
      if (want == 'D') CHECK(nd.pot_type == v["pot_type"].get<std::string>());
    }
  }
  CHECK(files >= 5);
}

TEST(api_mccfr_stub_rejects_other_spots) {
  auto rejected = [](const std::string& text) {
    try {
      stub::parse_mc_spot(text);
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  CHECK(rejected(R"({"schema":"gs.spot/2"})"));
  CHECK(rejected("not json"));
  const std::string hu = read_json(src("schemas/examples/v2/S3_QsJh2h.ispot"))["spot"].dump();
  CHECK(rejected(hu));  // postflop-rooted: the HU engine's
  // A gs.spotdoc/2 holding a preflop spot is accepted (the stub reads its `spot`).
  const std::string doc = read_json(src("schemas/examples/v2/6max_100bb.ispot")).dump();
  CHECK_EQ(stub::McTree(stub::parse_mc_spot(doc)).counts().decisions, int64_t(522));
}

// Limps: without tree.open_limps (the default) only the SB completes when folded to; with it, limps from every
// position build without a multiway flop (the second limp is not offered). A profile that offers nothing legal
// is a spot error (kInvalidArgument), not an internal one.
TEST(api_mccfr_stub_profile_errors) {
  const std::string head =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50},)"
      R"("start":{"street":"preflop"},"seats":[{"id":"SB","stack":10000},{"id":"BB","stack":10000},)"
      R"({"id":"BTN","stack":10000}],)";
  const std::string rules =
      R"("preflop":[{"when":{"level":0},"allow":["fold","call","check","raise"],"raise":["3bb"]},)"
      R"({"allow":["fold","call","allin"]}]}})";
  // The rules ask for limps everywhere; open limps are off: BTN may not limp, the SB completes when folded to
  // (spot_v2.md §5.3 rule 4a).
  const stub::McTree off(stub::parse_mc_spot(head + R"("tree":{"kind":"rules",)" + rules));
  Status st;
  CHECK(off.walk("C", st).empty());
  CHECK(st.code == Code::kNotFound);
  CHECK(!off.walk("F/C/X", st).empty() && st.ok());
  // With open limps every seat may limp or check: the second limp is not offered (rule 4b).
  const stub::McTree limps(stub::parse_mc_spot(head + R"("tree":{"kind":"rules","open_limps":true,)" + rules));
  CHECK(limps.counts().flop_roots > 0);
  CHECK(!limps.walk("C", st).empty() && st.ok());
  CHECK(limps.walk("C/C", st).empty());  // BTN limps; the SB may not complete into a 3-way limped pot
  CHECK(st.code == Code::kNotFound);
  // Only `check` everywhere: facing the blinds nothing is legal.
  bool profile_error = false;
  try {
    const stub::McTree t(stub::parse_mc_spot(head + R"("tree":{"kind":"rules","preflop":[{"allow":["check"]}]}})"));
  } catch (const std::invalid_argument& e) {
    profile_error = std::string(e.what()).rfind("/tree/preflop:", 0) == 0;
  }
  CHECK(profile_error);
}

// The facade over the stub: an N-seat preflop engine (C1 addendum, mccfr.md §7).
TEST(api_mccfr_stub_facade) {
  for (const EngineInfo& e : engines()) CHECK(e.id != "nlhe_mccfr_stub");  // the stub is not listed (nlhe_mccfr is)
  Status st;
  JobRef job(job_create("nlhe_mccfr_stub", st));
  CHECK(job && st.ok());
  if (!job) return;
  CHECK(job->build("", {"nlhe_mccfr_stub", 0, Performance::kBalanced, ""}).ok());
  const Progress ready = wait_for(*job.p, JobState::kReady);
  CHECK(ready.state == JobState::kReady);
  CHECK(ready.memory_bytes == uint64_t(1125) * 169 * 12);
  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (!sol) return;
  const Capabilities caps = sol->capabilities();
  CHECK(caps.multiway && caps.preflop && caps.sampled && !caps.card_abstraction);
  CHECK(!caps.exact_values && !caps.exploitability);
  CHECK(!caps.runouts);  // the engine's value (mccfr.md §7), not the heads-up facade's E9 default
  CHECK_EQ(caps.max_seats, 10);

  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy | kReach;
  NavResult r = sol->navigate(q);
  CHECK(r.status.ok());
  const NodeView& v = r.node;
  CHECK_EQ(v.seats.size(), size_t(6));
  CHECK(v.seats[2].id == "UTG" && v.seats[2].role == "UTG");
  CHECK_EQ(v.header.actor, 2);
  CHECK(v.header.street == Street::kPreflop);
  CHECK_EQ(v.header.pot, int64_t(150));
  CHECK_EQ(v.header.actions.size(), size_t(2));
  CHECK(v.header.actions[0].token == "F" && v.header.actions[1].token == "R250");
  CHECK(v.header.pio_id.empty());
  CHECK_EQ(v.present.size(), size_t(6 * kNumCombos));
  CHECK_EQ(v.strategy.size(), size_t(2 * kNumCombos));
  CHECK(v.values_estimated);
  for (int c = 0; c < kNumCombos; c += 97) CHECK_NEAR(v.strategy[size_t(c)] + v.strategy[size_t(kNumCombos + c)], 1.0, 1e-5);

  q.path = "F/F/F/R250";
  r = sol->navigate(q);
  CHECK(r.status.ok());
  CHECK_EQ(r.line.size(), size_t(5));
  CHECK_EQ(r.node.header.actor, 0);  // SB
  CHECK_EQ(r.node.header.actions.size(), size_t(4));
  CHECK(r.node.header.actions[2].token == "R1000" && r.node.header.actions[3].token == "A10000");
  CHECK(r.node.header.actions[2].kind == ActionKind::kRaise && r.node.header.actions[3].kind == ActionKind::kAllIn);
  CHECK_EQ(r.line[3].taken, 1);  // BTN raised
  CHECK(sol->navigate({"UTG:F/HJ:F/CO:F/BTN:R250", kStrategy, 0, true, true}).status.ok());
  CHECK(sol->navigate({"HJ:F", kStrategy, 0, true, true}).status.code == Code::kInvalidArgument);
  CHECK(sol->navigate({"F/F/F/R300", kStrategy, 0, true, true}).status.code == Code::kNotFound);

  // UA1 (gui_contracts.md §4.15): the stub has no postflop, so its heads-up flop root offers no flop and says why.
  const ChanceView ch = sol->chance("F/F/F/R250/F/C");
  CHECK(ch.status.code == Code::kNotFound);
  CHECK(ch.status.message == "this solution has no postflop" && ch.status.location == "F/F/F/R250/F/C");
  CHECK(ch.postflop == PostflopState::kNoPostflop && ch.postflop_reason == ch.status.message);
  CHECK_EQ(ch.cards_per_deal, 3);
  CHECK(ch.street == Street::kFlop);
  CHECK_EQ(ch.cards.size(), size_t(52));
  for (const CardOutcome& o : ch.cards) CHECK(o.state == CardState::kDead && o.representative == -1);
  const NavResult root = sol->navigate({"F/F/F/R250/F/C", kStrategy | kReach, 0, true, true});
  CHECK(root.status.ok() && root.node.header.kind == NodeKind::kChance);
  CHECK(root.node.header.street == Street::kPreflop);  // the street the chance node ends
  CHECK(root.node.live_seats == (I32Vec{1, 5}));      // BB (OOP) and BTN
  CHECK(root.node.flags.postflop == PostflopState::kNoPostflop && !root.node.flags.postflop_available);
  CHECK(root.node.flags.postflop_reason == "this solution has no postflop");
  CHECK(!root.node.flags.abstracted && !root.node.flags.runouts && !root.node.flags.locks && !root.node.flags.tree_edit);
  const NodeView two = live_seat_view(root.node);  // a heads-up flop root: its two seats
  CHECK(two.seats.size() == 2 && two.seats[0].id == "BB" && two.seats[1].id == "BTN");
  CHECK(two.reach.size() == 2 * size_t(kNumCombos));
  if (two.reach.size() == 2 * size_t(kNumCombos))
    for (int c = 0; c < kNumCombos; ++c) {
      CHECK(two.reach[size_t(c)] == root.node.reach[size_t(kNumCombos + c)]);                 // BB
      CHECK(two.reach[size_t(kNumCombos + c)] == root.node.reach[size_t(5 * kNumCombos + c)]);  // BTN
    }
  // Decisions: no flags, no live seats.
  CHECK(r.node.live_seats.empty() && r.node.flags.postflop == PostflopState::kNone);
  CHECK(!r.node.flags.locks && !r.node.flags.runouts && r.node.flags.postflop_reason.empty());
  const NavResult past = sol->navigate({"F/F/F/R250/F/C/DQsJh2h", kStrategy, 0, true, true});
  CHECK(past.status.code == Code::kNotFound);
  CHECK(past.status.location == "DQsJh2h");
  Status cs;
  CHECK(sol->canonical_path("r:0:f", cs).empty());
  CHECK(cs.code == Code::kUnsupported);
  CHECK(sol->canonical_path("UTG:F", cs) == "F" && cs.ok());

  Targets t;
  t.target_metric = 0;
  t.max_iterations = 30;
  CHECK(job->go(t).ok());
  const Progress fin = wait_for(*job.p, JobState::kFinished);
  CHECK(fin.state == JobState::kFinished);
  double ev_sum = 0;
  int evs = 0;
  bool primary = false;
  for (const Metric& m : fin.metrics) {
    if (m.id.rfind("ev_seat", 0) == 0) {
      ev_sum += m.value;
      ++evs;
    }
    primary |= m.id == "avg_pos_regret_mbb";
  }
  CHECK(primary);
  CHECK_EQ(evs, 6);
  CHECK_NEAR(ev_sum, 0.0, 1e-6);
  const SaveResult sr = job->save("/nonexistent/x.isol", SaveMode::kStandard);
  CHECK(sr.status.code == Code::kUnsupported);

  // A gs.spot/1 spot fails the build with kFormat and the older-version message (MC0b, as every entry point);
  // another schema is kInvalidArgument (the stub reads gs.spot/2 rules spots only).
  JobRef bad(job_create("nlhe_mccfr_stub", st));
  bad->build(R"({"schema":"gs.spot/1"})", {});
  const Progress failed = wait_for(*bad.p, JobState::kFailed);
  CHECK(failed.state == JobState::kFailed);
  CHECK(failed.error.code == Code::kFormat && failed.error.message.find("older version") != std::string::npos);
  JobRef other(job_create("nlhe_mccfr_stub", st));
  other->build(R"({"schema":"gs.other/1"})", {});
  const Progress failed2 = wait_for(*other.p, JobState::kFailed);
  CHECK(failed2.state == JobState::kFailed && failed2.error.code == Code::kInvalidArgument);
}

// UA1 (gui_contracts.md §4.15): a three-way flop root (max_postflop_players 3) ends at equity: its live seats, the
// multiway reason in the flags, and no flop offered.
TEST(api_mccfr_stub_multiway_flop_root) {
  std::string spot = stub::default_mc_spot_json();
  const std::string cap2 = "\"max_postflop_players\":2";
  CHECK(spot.find(cap2) != std::string::npos);
  spot.replace(spot.find(cap2), cap2.size(), "\"max_postflop_players\":3");
  Status st;
  JobRef job(job_create("nlhe_mccfr_stub", st));
  CHECK(job->build(spot, {"nlhe_mccfr_stub", 0, Performance::kBalanced, ""}).ok());
  CHECK(wait_for(*job.p, JobState::kReady).state == JobState::kReady);
  SolRef sol(job->solution());
  const std::string path = "F/F/F/R250/C/C";  // BTN opens, SB and BB call
  const NavResult r = sol->navigate({path, kReach, 0, true, true});
  CHECK(r.status.ok() && r.node.header.kind == NodeKind::kChance);
  CHECK(r.node.live_seats == (I32Vec{0, 1, 5}));
  CHECK(r.node.flags.postflop == PostflopState::kMultiway && !r.node.flags.postflop_available);
  CHECK(r.node.flags.postflop_reason == "multiway: ends at equity");
  CHECK(live_seat_view(r.node).seats.size() == 6);  // three live seats: no two-seat view
  const ChanceView ch = sol->chance(path);
  CHECK(ch.status.code == Code::kNotFound && ch.status.message == "multiway: ends at equity");
  CHECK(ch.postflop == PostflopState::kMultiway && ch.cards.size() == 52);
  for (const CardOutcome& o : ch.cards) CHECK(o.state == CardState::kDead);
  // A runout report never deals a flop.
  const RunoutReport rr = sol->runouts(path + "/D*", kStrategy);
  CHECK(!rr.status.ok());
}
