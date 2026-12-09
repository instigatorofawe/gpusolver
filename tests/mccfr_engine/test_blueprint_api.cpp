// MC10: a blueprint behind gs::api: build with a (synthetic) abstraction, browse postflop nodes (NodeView per
// combo with buckets, ChanceView at turn and river, lines), save gs.sol/2 nlhe_blueprint (Full, Standard,
// PreflopOnly), reopen and browse the same strategies, continue a Full save bit for bit, estimate.
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <thread>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gsol/gsol.hpp"
#include "mccfr_engine/preflop_backend.hpp"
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
  const fs::path d = fs::temp_directory_path() / "gpusolver_mc10_tests";
  fs::create_directories(d);
  return d / name;
}

json read_json(const fs::path& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return json::parse(ss.str());
}

// Heads-up 20 bb, the HU blueprint example's preflop rules, a one-size postflop tree.
std::string spot() {
  const fs::path ex = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "hu_100bb_blueprint.ispot";
  json s = read_json(ex)["spot"];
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

const std::string kOpts =
    R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":5,)"
    R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
    R"("pruning":{"start_round":2,"c":0.05},"value_deals":2048,"metric_deals":2048,)"
    R"("showdown":"dealt")";  // no heads-up combo table: nothing is generated (into the cache or the source tree)

Progress run(Job& job, const std::string& opts, uint32_t rounds) {
  EngineOptions eo{"nlhe_mccfr", 2, Performance::kBalanced, opts + "}"};
  if (!job.build(spot(), eo).ok()) return {};
  Progress p = wait_for(job, JobState::kReady);
  if (p.state != JobState::kReady) return p;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = rounds;
  job.go(t);
  return wait_for(job, JobState::kFinished);
}

const std::string kFlop = "C/X/DQsJh2h";  // limped pot: SB completes, BB checks; BB (OOP) acts on QsJh2h

NavResult nav(Solution& s, const std::string& path, uint32_t fields = kStrategy | kReach) {
  NodeQuery q;
  q.path = path;
  q.fields = fields;
  q.with_line = true;
  return s.navigate(q);
}

const Metric* metric(const MetricVec& m, const std::string& id) {
  for (const Metric& x : m)
    if (x.id == id) return &x;
  return nullptr;
}

}  // namespace

TEST(mc10_api_build_browse_save_open) {
  Status cs;
  JobRef job(job_create("nlhe_mccfr", cs));
  CHECK(bool(job));
  const Progress p = run(*job.p, kOpts, 4);
  CHECK(p.state == JobState::kFinished);
  const Metric* pr = metric(p.metrics, "pruned_pct");
  CHECK(pr && pr->value > 0 && pr->value < 100);
  SolRef live(job->solution());
  CHECK(live->capabilities().card_abstraction);

  // A flop decision: per combo strategy from the actor's bucket, board combos absent, line of 4 headers.
  const NavResult f = nav(*live.p, kFlop, kStrategy | kReach | kValues | kActionValues);
  CHECK(f.status.ok());
  CHECK(f.line.size() == 4);
  const NodeView& v = f.node;
  CHECK(v.header.kind == NodeKind::kDecision && v.header.street == Street::kFlop);
  CHECK(v.header.actor == 0);  // BB, the first seat in postflop order
  CHECK(v.header.board.size() == 3);
  CHECK(v.header.pot == 200);
  CHECK(v.resolved_path == kFlop);
  const size_t A = v.header.actions.size();
  CHECK(A >= 2 && v.header.actions[0].token == "X");
  CHECK(v.strategy.size() == A * gs::kNumCombos);
  CHECK(v.bucket.size() == size_t(gs::kNumCombos));
  const gs::CardMask board = gs::mask_of(*gs::parse_cards("QsJh2h"));
  int present = 0;
  for (int c = 0; c < gs::kNumCombos; ++c) {
    const bool on = gs::combo_mask(c) & board;
    CHECK(on == (v.bucket[size_t(c)] == 0xFFFF));
    if (on) CHECK(!v.present[size_t(c)]);
    if (!v.present[size_t(c)]) continue;
    ++present;
    double sum = 0;
    for (size_t a = 0; a < A; ++a) sum += v.strategy[a * gs::kNumCombos + size_t(c)];
    CHECK(std::abs(sum - 1) < 1e-4);
  }
  CHECK(present > 100);
  CHECK(v.ev.size() == 2 * size_t(gs::kNumCombos) && v.action_ev.size() == A * gs::kNumCombos);
  CHECK(v.action_freq.size() == A);
  // Two combos in one bucket play the same strategy.
  for (int c = 0, d = 1; d < gs::kNumCombos; ++d) {
    if (!v.present[size_t(c)] || !v.present[size_t(d)] || v.bucket[size_t(c)] != v.bucket[size_t(d)]) continue;
    for (size_t a = 0; a < A; ++a)
      CHECK(v.strategy[a * gs::kNumCombos + size_t(c)] == v.strategy[a * gs::kNumCombos + size_t(d)]);
    break;
  }

  // Paths: any flop card order resolves to the sorted form; one card at a flop root is not a flop.
  Status st;
  CHECK(live->canonical_path("C/X/D2hQsJh", st) == kFlop && st.ok());
  CHECK(nav(*live.p, "C/X/DQs").status.code == Code::kNotFound);
  CHECK(nav(*live.p, "C/X/DQsQsJh").status.code == Code::kInvalidArgument);
  CHECK(nav(*live.p, kFlop + "/B999").status.code == Code::kNotFound);
  // Turn: the chance node after check-check, then a turn decision with four board cards.
  const ChanceView ch = live->chance(kFlop + "/X/X");
  CHECK(ch.status.ok() && ch.cards_per_deal == 1 && ch.street == Street::kTurn && ch.cards.size() == 52);
  int deadc = 0;
  for (const auto& c : ch.cards) deadc += c.state == CardState::kDead;
  CHECK(deadc == 3);
  const NavResult t = nav(*live.p, kFlop + "/X/X/D3c");
  CHECK(t.status.ok() && t.node.header.street == Street::kTurn && t.node.header.board.size() == 4);
  CHECK(nav(*live.p, kFlop + "/X/X/DQs").status.code == Code::kNotFound);  // already on the board
  const NavResult rv = nav(*live.p, kFlop + "/X/X/D3c/X/X/D4d");
  CHECK(rv.status.ok() && rv.node.header.street == Street::kRiver && rv.node.header.board.size() == 5);
  // Terminal: a flop bet and a fold.
  const std::string bet = kFlop + "/" + v.header.actions[1].token;
  const NavResult fb = nav(*live.p, bet + "/F");
  CHECK(fb.status.ok() && fb.node.header.kind == NodeKind::kTerminalFold);

  // Saves: Full, Standard, PreflopOnly.
  const fs::path full = scratch("bp_full.gsol"), stdf = scratch("bp_std.gsol"), pre = scratch("bp_pre.gsol");
  CHECK(job->save(full.string(), SaveMode::kFull).status.ok());
  CHECK(job->save(stdf.string(), SaveMode::kStandard).status.ok());
  CHECK(job->save(pre.string(), SaveMode::kPreflopOnly).status.ok());
  {
    const gs::solfile::FileInfo fi = gs::solfile::read_container(full.string(), [](const std::string&) { return true; });
    CHECK(fi.header["game"].as_string("game") == "nlhe_blueprint");
    CHECK(fi.header["abstraction"]["fingerprint"].as_string("f") == "synthetic:mod:8,8,8");
    CHECK(fi.header["layout"]["buckets"]["turn"].as_int("b") == 8);
    CHECK(fi.find("strategy/flop/buckets") && fi.find("strategy/river/buckets") && fi.find("state/regrets"));
  }
  {
    const SolutionProbe pr = probe_solution(stdf.string());
    CHECK(pr.status.ok() && pr.abstraction_available);
    CHECK(probe_solution(full.string()).resumable);
    CHECK(!gs::mccfr_engine::abstraction_available(
        R"({"abstraction":{"fingerprint":"sha256:)" + std::string(64, 'e') + R"(","file_hint":"nowhere.gsabs"}})"));
    CHECK(gs::mccfr_engine::abstraction_available(R"({"game":"nlhe_preflop"})"));
  }
  Status os;
  SolRef opened(solution_open(stdf.string(), kLoadDefault, os));
  if (!os.ok()) std::fprintf(stderr, "open: %s\n", os.message.c_str());
  CHECK(os.ok() && bool(opened));
  if (!opened) return;
  const NavResult g = nav(*opened.p, kFlop);
  CHECK(g.status.ok());
  CHECK(g.node.strategy.size() == v.strategy.size());
  double maxd = 0;
  for (size_t i = 0; i < v.strategy.size(); ++i) maxd = std::max(maxd, double(std::abs(v.strategy[i] - g.node.strategy[i])));
  CHECK(maxd < 1e-6);
  CHECK(g.node.bucket == v.bucket);
  const NavResult gv = nav(*opened.p, kFlop, kValues);
  CHECK(gv.status.ok() && gv.node.ev.size() == 2 * size_t(gs::kNumCombos));
  // Save As of the opened blueprint keeps the postflop sections.
  const fs::path again = scratch("bp_std2.gsol");
  CHECK(opened->save(again.string(), SaveMode::kStandard).status.ok());
  SolRef opened2(solution_open(again.string(), kLoadDefault, os));
  CHECK(os.ok() && nav(*opened2.p, kFlop).node.strategy == g.node.strategy);
  // The preflop-only save has no postflop.
  SolRef po(solution_open(pre.string(), kLoadDefault, os));
  CHECK(os.ok());
  CHECK(nav(*po.p, "C/X").status.ok());
  CHECK(nav(*po.p, kFlop).status.code == Code::kNotFound);
}

// A Full save continues bit for bit in deterministic mode: N + checkpoint + N = 2N, postflop included.
TEST(mc10_api_continue_full) {
  Status s;
  JobRef a(job_create("nlhe_mccfr", s));
  CHECK(run(*a.p, kOpts, 3).state == JobState::kFinished);
  const fs::path full = scratch("bp_cont.gsol");
  CHECK(a->save(full.string(), SaveMode::kFull).status.ok());
  // Another pruning threshold factor is another game: refused (the state saves c).
  JobRef other_c(job_create("nlhe_mccfr", s));
  CHECK(other_c->build_from_file(full.string(), {"nlhe_mccfr", 2, Performance::kBalanced,
                                                 R"({"pruning":{"start_round":2,"c":1000}})"})
            .ok());
  const Progress pc = wait_for(*other_c.p, JobState::kReady);
  CHECK(pc.state == JobState::kFailed && pc.error.code == Code::kUnsupported);
  CHECK(pc.error.message.find("pruning.c") != std::string::npos);
  JobRef b(job_create("nlhe_mccfr", s));
  CHECK(b->build_from_file(full.string(), {"nlhe_mccfr", 2, Performance::kBalanced, ""}).ok());
  CHECK(wait_for(*b.p, JobState::kReady).state == JobState::kReady);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 6;
  b->go(t);
  CHECK(wait_for(*b.p, JobState::kFinished).state == JobState::kFinished);
  JobRef c(job_create("nlhe_mccfr", s));
  CHECK(run(*c.p, kOpts, 6).state == JobState::kFinished);
  SolRef sb(b->solution()), sc(c->solution());
  for (const std::string& path : {std::string("-"), kFlop, kFlop + "/X/X/D3c"}) {
    const NavResult x = nav(*sb.p, path), y = nav(*sc.p, path);
    CHECK(x.status.ok() && y.status.ok());
    CHECK(x.node.strategy == y.node.strategy);
  }
}

// MC18: a blueprint's preflop decisions lock (and play their lock through its postflop); its postflop (bucket)
// nodes are not lockable in v1 (kUnsupported at the lock's path).
TEST(mc18_blueprint_preflop_locks_only) {
  Status s;
  JobRef job(job_create("nlhe_mccfr", s));
  EngineOptions eo{"nlhe_mccfr", 2, Performance::kBalanced, kOpts + "}"};
  CHECK(job && job->build(spot(), eo).ok());
  if (!job) return;
  CHECK(wait_for(*job.p, JobState::kReady).state == JobState::kReady);
  SolRef live(job->solution());
  const NavResult root = nav(*live.p, "-");
  const size_t k = root.node.header.actions.size();
  json rows = json::array();
  for (size_t a = 0; a < k; ++a) rows.push_back(std::vector<double>(gs::kNumCombos, a == 0 ? 0.0 : 1.0));
  json d = {{"schema", "gs.locks/1"}, {"locks", json::array({{{"path", "-"}, {"strategy", rows}}})}};
  const LockResult ok = job->apply_locks(d.dump());
  CHECK(ok.status.ok() && ok.applied && ok.rows == gs::kNumCombos);
  json post = {{"schema", "gs.locks/1"},
               {"locks", json::array({{{"path", kFlop}, {"strategy", json::array({rows[0], rows[1]})}}})}};
  const LockResult r = job->check_locks(post.dump());
  CHECK(r.status.code == Code::kUnsupported && r.status.location == "/locks/0/path");
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 2;
  job->go(t);
  CHECK(wait_for(*job.p, JobState::kFinished).state == JobState::kFinished);
  const NavResult after = nav(*live.p, "-");
  bool locked = after.status.ok();
  for (int c = 0; c < gs::kNumCombos && locked; ++c)
    locked = after.node.strategy[size_t(c)] == 0.0f;  // the first action is never played
  CHECK(locked);
}

// estimate: per-street decisions and the node x bucket store; without an abstraction the flop roots stay leaves.
TEST(mc10_api_estimate) {
  EngineOptions eo{"nlhe_mccfr", 0, Performance::kBalanced, kOpts + "}"};
  const Estimate e = estimate(spot(), eo);
  CHECK(e.status.ok());
  CHECK(e.streets.size() == 4);
  const json d = json::parse(e.details_json);
  CHECK(d.contains("postflop") && d["postflop"]["buckets"][0] == 8);
  EngineOptions none{"nlhe_mccfr", 0, Performance::kBalanced, ""};
  const Estimate e0 = estimate(spot(), none);
  CHECK(e0.status.ok() && e0.streets.size() == 1 && !e0.warnings.empty());
  // A missing abstraction file fails the build with kUnsupported.
  Status s;
  JobRef j(job_create("nlhe_mccfr", s));
  EngineOptions miss{"nlhe_mccfr", 1, Performance::kBalanced,
                     R"({"showdown":"dealt","abstraction":{"fingerprint":"sha256:)" + std::string(64, 'e') + R"("}})"};
  CHECK(j->build(spot(), miss).ok());
  const Progress p = wait_for(*j.p, JobState::kReady);
  CHECK(p.state == JobState::kFailed);
  CHECK(p.error.code == Code::kUnsupported);
  CHECK(p.error.message.find("abstraction file not found") != std::string::npos);
}
