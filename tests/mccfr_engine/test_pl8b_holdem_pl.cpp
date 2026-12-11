// PL8 second slice (docs/design/pl8.md §10.5 G15): pot-limit hold'em preflop spots on nlhe_mccfr's hold'em backend
// (169 classes): the job, capabilities, values, locks, LBR, saves that open and continue; and the "last action =
// all-in" audit (pl3r.md §9.5): the node form every query reads marks an action all-in exactly where the compiled
// tree's edge is an all-in, and a pot-limit maximum short of the stack stays a raise.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "mccfr_engine/nlhe_game.hpp"
#include "mccfr_engine/play_common.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "pl8_testing.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace stub = gs::api::stub;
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

Progress run(Job& job, const std::string& spot, const std::string& opts, uint32_t rounds, int threads = 2) {
  EngineOptions eo{"nlhe_mccfr", threads, Performance::kBalanced, opts};
  if (!job.build(spot, eo).ok()) return {};
  Progress p = wait_for(job, JobState::kReady);
  if (p.state != JobState::kReady) return p;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = rounds;
  job.go(t);
  return wait_for(job, JobState::kFinished);
}

// A scratch file in this process's own directory (parallel ctest runs never share it), removed at exit.
fs::path scratch(const std::string& name) {
  static const gs::test::ScopedTempDir dir("gpusolver_pl8b_tests");
  return dir / name;
}

const Metric* metric(const MetricVec& m, const std::string& id) {
  for (const Metric& x : m)
    if (x.id == id) return &x;
  return nullptr;
}

// Pot-limit hold'em, 20 bb, the sized pot-limit menu, a one-size postflop tree for heads-up flops.
std::string plhe_spot() {
  return pl8test::spot("nlhe", "pl", {2000, 2000}, pl8test::menu_rules(), 0, false,
                       json::array({pl8test::small_entry()}))
      .dump();
}

// No heads-up combo table: nothing is generated (into the cache or the source tree).
const std::string kOpts =
    R"({"mode":"deterministic","traversals_per_iteration":2048,"batch":128,"seed":5,)"
    R"("abstraction":{"fingerprint":"synthetic:mod:8,8,8"},"buckets":{"flop":8,"turn":8,"river":8},)"
    R"("value_deals":2048,"metric_deals":2048,"showdown":"dealt"})";

}  // namespace

// The audit (pl3r.md §9.5): every reader of a preflop edge's kind goes through the compiled edge or McTree's action;
// they agree on every decision of pot-limit hold'em and PLO4 trees at several depths, and pot-limit maxima short of
// the stack are raises (a reader taking "last action = all-in" would mislabel them).
// Also checked per edge: gs.sol/2's tree bytes (incoming kind 7 exactly for an all-in edge, 6 for a raise) and, on
// hold'em trees, the hold'em game's play::action_code (fold / check / call / aggressive by the edge's kind).
TEST(pl8b_allin_audit) {
  namespace rules = gs::mccfr::rules;
  int64_t decisions = 0, raise_last = 0, allin = 0, mismatches = 0, codes = 0;
  for (const char* variant : {"nlhe", "plo4"})
    for (int stack : {1000, 2000, 10000})
      for (const json& rj : {pl8test::pot_rules(), pl8test::menu_rules()}) {
        const pl8test::Built b = pl8test::build(pl8test::spot(variant, "pl", {stack, stack, stack}, rj, 0, false,
                                                              json::array(), 3));
        const stub::McTree view(stub::parse_mc_spot(b.normalized));
        CHECK_EQ(view.nodes().size(), b.tree->size());
        const bool holdem = std::string(variant) == "nlhe";
        const std::vector<uint8_t> tb = rules::tree_v2_bytes(*b.tree, holdem ? 169 : 16432);
        const uint32_t record = 32 + 4 * uint32_t(b.tree->seats());
        std::unique_ptr<gs::mccfr::nlhe::PreflopGame> game;
        if (holdem) game = std::make_unique<gs::mccfr::nlhe::PreflopGame>(*b.tree, gs::mccfr::nlhe::GameSettings{});
        for (int32_t id = 0; id < int32_t(b.tree->size()); ++id) {
          if (b.tree->node(id).parent >= 0) {  // tree/v2 record: parent u32, kind, street, actor, incoming kind
            const rules::ActKind k = b.tree->edge_into(id).kind;
            const uint8_t in_kind = tb[12 + size_t(id) * record + 7];
            mismatches += (in_kind == 7) != (k == rules::ActKind::kAllIn) || (in_kind == 6) != (k == rules::ActKind::kRaise);
          }
          if (b.tree->node(id).kind != rules::NodeKind::kDecision) continue;
          ++decisions;
          const auto edges = b.tree->edges(id);
          const stub::McNode& nd = view.node(id);
          if (nd.actions.size() != edges.size()) {
            ++mismatches;
            continue;
          }
          for (size_t a = 0; a < edges.size(); ++a) {
            const bool ea = edges[a].kind == rules::ActKind::kAllIn;
            const bool va = nd.actions[a].kind == ActionKind::kAllIn;
            mismatches += ea != va || nd.children[a] != edges[a].child;
            allin += ea;
            if (game) {
              const int want = edges[a].kind == rules::ActKind::kFold    ? 0
                               : edges[a].kind == rules::ActKind::kCheck ? 1
                               : edges[a].kind == rules::ActKind::kCall  ? 2
                                                                         : 3;
              mismatches += gs::mccfr::nlhe::play::action_code(*game, uint32_t(id), int(a)) != want;
              ++codes;
            }
          }
          raise_last += edges.back().kind == rules::ActKind::kRaise;
        }
      }
  std::printf("  %lld decisions, %lld all-in edges, %lld decisions end in a raise, %lld action codes, %lld mismatches\n",
              (long long)decisions, (long long)allin, (long long)raise_last, (long long)codes, (long long)mismatches);
  CHECK_EQ(mismatches, int64_t(0));
  CHECK(raise_last > 0 && allin > 0 && codes > 0);
}

// pl8.md §10.10: check_preflop accepts Omaha spots now, so the hold'em game refuses an Omaha tree itself (dev tools
// that build nlhe::PreflopGame / nlhe::Engine from check_preflop would otherwise train hold'em on it).
TEST(pl8b_holdem_game_refuses_omaha_tree) {
  const pl8test::Built b = pl8test::build(pl8test::spot("plo4", "pl", {2000, 2000}, pl8test::pot_rules()), true);
  std::string why;
  try {
    gs::mccfr::nlhe::PreflopGame g(*b.tree, gs::mccfr::nlhe::GameSettings{});
  } catch (const std::invalid_argument& e) {
    why = e.what();
  }
  CHECK(why.find("/game/variant") != std::string::npos);
  const pl8test::Built h = pl8test::build(pl8test::spot("nlhe", "pl", {2000, 2000}, pl8test::pot_rules()), true);
  gs::mccfr::nlhe::PreflopGame g(*h.tree, gs::mccfr::nlhe::GameSettings{});  // pot-limit hold'em is hold'em
  CHECK_EQ(int(g.preflop_nodes()), int(h.tree->size()));
}

// G15: a pot-limit hold'em job on the hold'em backend: capabilities name nlhe / pl, root values, locks at a preflop
// decision, LBR on the blueprint, Full / Standard saves that reopen, and a Full save that continues bit for bit.
TEST(pl8b_holdem_pot_limit_job) {
  const std::string spot = plhe_spot();
  Status st;
  JobRef a(job_create("nlhe_mccfr", st));
  CHECK(a && st.ok());
  if (!a) return;
  const Progress pa = run(*a.p, spot, kOpts, 2);
  if (pa.state != JobState::kFinished) std::printf("  job: %s\n", pa.error.message.c_str());
  CHECK(pa.state == JobState::kFinished);
  CHECK(metric(pa.metrics, "ev_seat0") != nullptr);
  SolRef live(a->solution());
  CHECK(bool(live));
  if (!live) return;
  const Capabilities c = live->capabilities();
  CHECK(c.variants == StringVec{"nlhe"} && c.limits == StringVec{"pl"});
  CHECK(c.node_locking && c.card_abstraction);
  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy | kValues;
  const NavResult root = live->navigate(q);
  CHECK(root.status.ok());
  CHECK_EQ(root.node.strategy.size(), root.node.header.actions.size() * size_t(gs::kNumCombos));
  CHECK_EQ(root.node.seat_ev.size(), size_t(2));
  // The pot-limit maximum at 20 bb is short of the stack at the root (a raise to 3 bb), not an all-in.
  CHECK(root.node.header.actions.back().kind == ActionKind::kRaise);
  // A lock at the root: never fold.
  const size_t k = root.node.header.actions.size();
  json rows = json::array();
  for (size_t x = 0; x < k; ++x) rows.push_back(std::vector<double>(gs::kNumCombos, x == 0 ? 0.0 : 1.0));
  const json doc = {{"schema", "gs.locks/1"}, {"locks", json::array({{{"path", "-"}, {"strategy", rows}}})}};
  const LockResult lr = a->check_locks(doc.dump());
  if (!lr.status.ok()) std::printf("  locks: %s\n", lr.status.message.c_str());
  CHECK(lr.status.ok() && lr.rows == gs::kNumCombos);
  // LBR on the live blueprint.
  LbrQuery lq;
  lq.deals = 200;
  lq.threads = 2;
  const LbrReport lbr = live->lbr(lq);
  if (!lbr.status.ok()) std::printf("  lbr: %s\n", lbr.status.message.c_str());
  CHECK(lbr.status.ok() && std::isfinite(lbr.lbr_mbb));
  std::printf("  pot-limit hold'em: LBR %.0f +- %.0f mbb over %lld deals\n", lbr.lbr_mbb, lbr.se_mbb,
              (long long)lbr.deals);
  // Saves: Full and Standard open with the same root strategy (f32) and name nlhe / pl.
  const fs::path full = scratch("plhe_full.gsol"), stdf = scratch("plhe_std.gsol"), cont = scratch("plhe_cont.gsol"),
                 ref = scratch("plhe_ref.gsol");
  CHECK(a->save(full.string(), SaveMode::kFull).status.ok());
  CHECK(a->save(stdf.string(), SaveMode::kStandard).status.ok());
  CHECK(gs::mccfr_engine::read_preflop_header(full.string()).classes == 169u);
  SolRef so(solution_open(stdf.string(), kLoadDefault, st));
  CHECK(bool(so) && st.ok());
  if (so) {
    CHECK(so->capabilities().limits == StringVec{"pl"});
    const std::vector<float> opened = so->navigate({"-", kStrategy}).node.strategy;  // f32 rows, k - 1 stored
    CHECK_EQ(opened.size(), root.node.strategy.size());
    double worst = 0;
    for (size_t i = 0; i < opened.size() && i < root.node.strategy.size(); ++i)
      worst = std::max(worst, double(std::abs(opened[i] - root.node.strategy[i])));
    CHECK(worst < 1e-6);
  }
  // Continue the Full save: 2 + 2 = 4 uninterrupted rounds.
  JobRef b(job_create("nlhe_mccfr", st));
  CHECK(b && b->build_from_file(full.string(), {"nlhe_mccfr", 3, Performance::kBalanced, ""}).ok());
  Progress pb = wait_for(*b.p, JobState::kReady);
  if (pb.state != JobState::kReady) std::printf("  resume: %s\n", pb.error.message.c_str());
  CHECK(pb.state == JobState::kReady);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 4;
  b->go(t);
  pb = wait_for(*b.p, JobState::kFinished);
  CHECK_EQ(pb.iteration, 4u);
  CHECK(b->save(cont.string(), SaveMode::kFull).status.ok());
  JobRef c2(job_create("nlhe_mccfr", st));
  CHECK(run(*c2.p, spot, kOpts, 4, 1).state == JobState::kFinished);
  CHECK(c2->save(ref.string(), SaveMode::kFull).status.ok());
  const auto fc = gs::mccfr_engine::read_preflop_header(cont.string());
  const auto fr = gs::mccfr_engine::read_preflop_header(ref.string());
  for (const char* sec : {"strategy/preflop", "state/regrets", "state/averages"})
    CHECK(gs::mccfr_engine::raw_section(fc, sec) == gs::mccfr_engine::raw_section(fr, sec));
}

// G14: the 169-class tree bytes are the old function's (hold'em files keep their tree section byte for byte): the
// FNV-1a 64 of each tree's bytes is pinned to main's tree_v2_bytes (8013fb98, before the class-count parameter;
// pl8.md §10.10), as are the gs.sol goldens of the other suites.
TEST(pl8b_holdem_tree_bytes_unchanged) {
  namespace rules = gs::mccfr::rules;
  const std::pair<const char*, uint64_t> pinned[] = {{"nl", 0xec396952b14eac49ull}, {"pl", 0xba7c3e3f865e507bull}};
  for (const auto& [limit, want] : pinned) {
    const pl8test::Built b = pl8test::build(pl8test::spot("nlhe", limit, {2000, 2000, 2000}, pl8test::menu_rules(), 0,
                                                          false, json::array(), 3));
    const std::vector<uint8_t> bytes = rules::tree_v2_bytes(*b.tree, 169);
    const uint64_t h = rules::fnv1a64(bytes);
    std::printf("  %s: %zu tree bytes, fnv1a64 %016llx\n", limit, bytes.size(), (unsigned long long)h);
    CHECK_EQ(h, want);
    CHECK(rules::tree_v2_bytes(*b.tree) == bytes);
    CHECK(rules::tree_v2_bytes(*b.tree, 16432) != bytes);
  }
}
