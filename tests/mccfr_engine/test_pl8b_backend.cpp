// PL8 second slice (docs/design/pl8.md §10.5): nlhe_mccfr on Omaha preflop-rooted spots. G12 the backend (routing,
// training equal to MC4's trainer on the variant game, range-level queries by class id, root values), G13 gs.sol/2
// PLO preflop rows (Full / Standard / Preflop-only, reopening, continuing bit for bit), G16 what Omaha refuses.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "mccfr_engine/mccfr_options.hpp"
#include "mccfr_engine/preflop_backend.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "mccfr_engine/variant_backend.hpp"
#include "mccfr_engine/variant_game.hpp"
#include "pl8_testing.hpp"
#include "temp_dir.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
namespace v = gs::mccfr::variant;
namespace me = gs::mccfr_engine;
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

Progress wait_for(Job& j, JobState s, double seconds = 120) {
  const auto t0 = std::chrono::steady_clock::now();
  Progress p;
  for (;;) {
    p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

Progress run(Job& job, const std::string& spot, const std::string& engine, const std::string& opts, uint32_t rounds,
             int threads = 2) {
  EngineOptions eo{engine, threads, Performance::kBalanced, opts};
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

const std::string kDet = R"({"mode":"deterministic","traversals_per_iteration":1024,"batch":256,"seed":3})";

std::string hu_plo4() { return pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules()).dump(); }

// A backend built and run directly (no JobCore), for the class rows.
std::unique_ptr<gs::session::SolveBackend> direct(const std::string& spot, const std::string& opts, uint32_t rounds,
                                                  int threads) {
  auto b = me::make_variant_backend();
  gs::session::BuildRequest req;
  req.spot_json = spot;
  req.options = {"nlhe_mccfr", threads, Performance::kBalanced, opts};
  b->build(req, [](const std::string&) {}, [](const std::string&) {});
  if (rounds) b->iterate(rounds);
  return b;
}

}  // namespace

// G12: an Omaha spot routes to the variant backend; its strategy equals MC4's trainer run directly on the variant game
// with the same options (deterministic mode: the same bits); the class rows and the range-level view agree.
TEST(pl8b_backend_equals_direct_trainer) {
  const std::string spot = hu_plo4();
  CHECK(me::is_omaha_preflop_spot(spot));
  CHECK(!me::is_omaha_preflop_spot(pl8test::spot("nlhe", "pl", {10000, 10000}, pl8test::pot_rules()).dump()));
  auto b = direct(spot, kDet, 3, 2);
  // The same game and trainer by hand.
  const pl8test::Built built = pl8test::build(json::parse(spot));
  v::GameSettings st;
  st.variant = v::GameVariant::of(gs::Variant::kPlo4);
  const v::VariantGame g(*built.tree, st);
  const me::detail::Options o = me::detail::parse_options(kDet, false, true);
  auto pool = pl8test::pool_of(1);
  gs::mccfr::Trainer<v::VariantGame> tr(g, o.trainer, *pool);
  tr.run_rounds(3);
  Status s;
  const me::ClassRows cr = me::variant_class_rows(*b, "-", s);
  CHECK(s.ok());
  CHECK_EQ(cr.classes, 16432u);
  CHECK_EQ(cr.actions, 3);
  int differ = 0;
  std::vector<double> want(size_t(cr.actions));
  for (uint32_t c = 0; c < cr.classes; ++c) {
    tr.average_strategy(0, c, want.data());
    for (int a = 0; a < cr.actions; ++a) differ += cr.rows[size_t(c) * size_t(cr.actions) + size_t(a)] != want[size_t(a)];
  }
  CHECK_EQ(differ, 0);
  // Root class weights: every class at its size (full ranges); the view's frequencies are the weighted rows.
  double tot = 0;
  for (uint32_t c = 0; c < cr.classes; ++c) tot += cr.weight[c];
  CHECK_EQ(tot, 270725.0);
  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy | kLineFreq;
  const NodeView nv = b->node(q);
  CHECK(nv.status.ok());
  CHECK_EQ(nv.seat_combos.size(), size_t(2));
  CHECK_EQ(nv.seat_combos[0], 270725.0);
  CHECK(nv.strategy.empty() && nv.present.empty() && nv.reach.empty());  // range level only (plo.md §6.2)
  double fsum = 0;
  for (int a = 0; a < cr.actions; ++a) {
    double f = 0;
    for (uint32_t c = 0; c < cr.classes; ++c) f += cr.weight[c] * cr.rows[size_t(c) * size_t(cr.actions) + size_t(a)];
    f /= tot;
    CHECK_NEAR(nv.action_freq[size_t(a)], f, 1e-9);
    CHECK_NEAR(nv.action_combos[size_t(a)], f * tot, 1e-6 * tot);
    fsum += nv.action_freq[size_t(a)];
  }
  CHECK_NEAR(fsum, 1.0, 1e-9);
  CHECK_EQ(nv.header.line_freq, 1.0);
  // The class rows of a non-decision path, and of another backend, are refused.
  me::variant_class_rows(*b, "F", s);
  CHECK(s.code == Code::kInvalidArgument);
}

// G12 through gs::api: routing, metrics, capabilities, queries, root values, a three-seat spot and a blueprint on the
// placeholder buckets.
TEST(pl8b_backend_api_job) {
  Status st;
  JobRef j(job_create("nlhe_mccfr", st));
  CHECK(j && st.ok());
  if (!j) return;
  const Progress p = run(*j.p, hu_plo4(), "nlhe_mccfr", kDet, 2);
  if (p.state != JobState::kFinished) std::printf("  job: %s\n", p.error.message.c_str());
  CHECK(p.state == JobState::kFinished);
  CHECK(metric(p.metrics, "avg_pos_regret_mbb") != nullptr);
  const Metric* e0 = metric(p.metrics, "ev_seat0");
  const Metric* e1 = metric(p.metrics, "ev_seat1");
  CHECK(e0 && e1 && std::isfinite(e0->value) && std::abs(e0->value + e1->value) < 1e-6);
  SolRef s(j->solution());
  CHECK(bool(s));
  if (!s) return;
  const Capabilities c = s->capabilities();
  CHECK(c.variants == StringVec{"plo4"} && c.limits == StringVec{"pl"});
  CHECK(c.preflop && c.sampled && !c.node_locking && !c.exact_values && !c.card_abstraction);
  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy | kValues;
  const NavResult r = s->navigate(q);
  CHECK(r.status.ok());
  CHECK_EQ(r.node.header.actions.size(), size_t(3));
  CHECK_EQ(r.node.seat_ev.size(), size_t(2));
  if (r.node.seat_ev.size() == 2) CHECK_NEAR(r.node.seat_ev[0] + r.node.seat_ev[1], 150.0, 1e-6);  // the blinds
  // A line, a terminal, the flop root (no postflop in this solution).
  const std::string call = r.node.header.actions[1].token;
  const LineResult ln = s->line(call);
  CHECK(ln.status.ok() && ln.nodes.size() == 2);
  if (ln.nodes.size() == 2) CHECK_EQ(ln.nodes[0].taken, 1);
  CHECK(s->navigate({"F", kStrategy}).node.header.kind == NodeKind::kTerminalFold);
  std::string flop;  // SB calls, BB checks: the flop root
  {
    NodeQuery q2;
    q2.path = call;
    const NavResult r2 = s->navigate(q2);
    for (const Action& a : r2.node.header.actions)
      if (a.kind == ActionKind::kCheck) flop = call + "/" + a.token;
  }
  CHECK(!flop.empty());
  const ChanceView cv = s->chance(flop);
  CHECK(cv.postflop == PostflopState::kNoPostflop && !cv.status.ok());
  CHECK(s->navigate({flop + "/DAhKd2c", kStrategy}).status.code == Code::kNotFound);
  Status cs;
  CHECK(s->canonical_path(call, cs) == call && cs.ok());
  // G16: what an Omaha solution refuses.
  CHECK(j->check_locks(R"({"schema":"gs.locks/1","locks":[]})").status.code == Code::kUnsupported);
  LbrQuery lq;
  CHECK(s->lbr(lq).status.code == Code::kUnsupported);
  CHECK(s->project(flop).status.code != Code::kOk);
  CHECK(s->head_to_head(*s.p, H2hQuery{}).status.code == Code::kUnsupported);
}

// G12: a three-seat PLO4 spot builds and trains; a PLO4 blueprint on the merged placeholder trains, saves Preflop-only
// and refuses its postflop paths.
TEST(pl8b_backend_three_way_and_blueprint) {
  Status st;
  {
    JobRef j(job_create("nlhe_mccfr", st));
    const Progress p =
        run(*j.p, pl8test::spot("plo4", "pl", {1500, 1500, 1500}, pl8test::pot_rules(), 0, true, json::array(), 3).dump(),
            "nlhe_mccfr", kDet, 1);
    if (p.state != JobState::kFinished) std::printf("  3-way: %s\n", p.error.message.c_str());
    CHECK(p.state == JobState::kFinished);
  }
  const std::string bp = pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules(), 0, false,
                                       json::array({pl8test::small_entry()}))
                             .dump();
  JobRef j(job_create("nlhe_mccfr", st));
  const Progress p =
      run(*j.p, bp, "nlhe_mccfr",
          R"({"mode":"deterministic","traversals_per_iteration":1024,"batch":256,"abstraction":{"fingerprint":"synthetic:merged:4:16,32,32"}})",
          1);
  if (p.state != JobState::kFinished) std::printf("  blueprint: %s\n", p.error.message.c_str());
  CHECK(p.state == JobState::kFinished);
  SolRef s(j->solution());
  if (!s) return;
  CHECK(s->capabilities().card_abstraction);
  CHECK(j->save(scratch("bp_std.gsol").string(), SaveMode::kStandard).status.code == Code::kUnsupported);
  CHECK(j->save(scratch("bp_pre.gsol").string(), SaveMode::kPreflopOnly).status.ok());
  const NavResult r = s->navigate({"C/X", kStrategy});
  CHECK(r.status.ok());
  CHECK(r.node.flags.postflop == PostflopState::kNoPostflop);
  CHECK(s->navigate({"C/X/DAhKd2c", kStrategy}).status.code == Code::kUnsupported);
  SolRef o(solution_open(scratch("bp_pre.gsol").string(), kLoadDefault, st));
  CHECK(bool(o) && st.ok());
  if (o) CHECK(o->navigate({"-", kStrategy}).status.ok());
  // A hold'em placeholder or another K is refused.
  JobRef k(job_create("nlhe_mccfr", st));
  const Progress pk = run(*k.p, bp, "nlhe_mccfr", R"({"abstraction":{"fingerprint":"synthetic:mod:16,32,32"}})", 1);
  CHECK(pk.state == JobState::kFailed);
  JobRef k5(job_create("nlhe_mccfr", st));
  const Progress p5 = run(*k5.p, bp, "nlhe_mccfr", R"({"abstraction":{"fingerprint":"synthetic:merged:5:16,32,32"}})", 1);
  CHECK(p5.state == JobState::kFailed);
}

// G13: gs.sol/2 PLO preflop rows: the header, reopening, Save As, and a Full save that continues bit for bit.
TEST(pl8b_backend_gsol_rows) {
  const std::string spot = hu_plo4();
  const fs::path full = scratch("plo4_full.gsol"), stdf = scratch("plo4_std.gsol"), pre = scratch("plo4_pre.gsol"),
                 cont = scratch("plo4_cont.gsol"), ref = scratch("plo4_ref.gsol"), as = scratch("plo4_as.gsol");
  Status st;
  JobRef a(job_create("nlhe_mccfr", st));
  const Progress pa = run(*a.p, spot, "nlhe_mccfr", kDet, 3, 2);
  CHECK(pa.state == JobState::kFinished);
  CHECK(a->save(full.string(), SaveMode::kFull).status.ok());
  CHECK(a->save(stdf.string(), SaveMode::kStandard).status.ok());
  CHECK(a->save(pre.string(), SaveMode::kPreflopOnly).status.ok());
  const me::PreflopFile f = me::read_preflop_header(full.string());
  CHECK(f.game == "plo4_preflop");
  CHECK_EQ(f.classes, 16432u);
  CHECK(f.hand_space_json == R"({"cards":4,"count":270725,"order":"colex","variant":"plo4"})");
  const json h = json::parse(f.info.header_text);
  CHECK(h["layout"]["classes"] == 16432);
  CHECK(h["layout"]["hand_space"]["variant"] == "plo4");
  CHECK(json::parse(f.summary_preflop_json)["nodes"].size() == 12);
  // Reopened: the saved f32 rows exactly, through the class rows of a directly opened backend; through gs::api the
  // same root frequencies as the live solution (f32 rounding).
  {
    auto o = me::open_variant_solution(full.string(), st);
    CHECK(bool(o) && st.ok());
    auto live = direct(spot, kDet, 3, 1);
    Status s1, s2;
    const me::ClassRows ro = me::variant_class_rows(*o, "-", s1), rl = me::variant_class_rows(*live, "-", s2);
    CHECK(s1.ok() && s2.ok() && ro.rows.size() == rl.rows.size());
    int bad = 0;
    for (size_t i = 0; i < ro.rows.size() && i < rl.rows.size(); ++i) {
      const size_t k = size_t(ro.actions);
      if (i % k == k - 1) continue;  // the remainder
      bad += ro.rows[i] != double(float(rl.rows[i]));
    }
    CHECK_EQ(bad, 0);
  }
  SolRef sl(a->solution()), so(solution_open(stdf.string(), kLoadDefault, st));
  CHECK(bool(so) && st.ok());
  if (sl && so) {
    const NavResult x = sl->navigate({"-", kStrategy}), y = so->navigate({"-", kStrategy});
    CHECK(x.node.action_freq.size() == y.node.action_freq.size());
    for (size_t i = 0; i < x.node.action_freq.size() && i < y.node.action_freq.size(); ++i)
      CHECK_NEAR(x.node.action_freq[i], y.node.action_freq[i], 1e-6);
    CHECK(so->capabilities().variants == StringVec{"plo4"});
    CHECK(!so->capabilities().resumable);
    // Save As of the opened file keeps the strategy section's bytes.
    CHECK(so->save(as.string(), SaveMode::kStandard).status.ok());
    CHECK(me::raw_section(me::read_preflop_header(as.string()), "strategy/preflop") ==
          me::raw_section(me::read_preflop_header(stdf.string()), "strategy/preflop"));
  }
  SolRef sp(solution_open(pre.string(), kLoadDefault, st));
  CHECK(bool(sp) && st.ok());
  // Continue the Full save for 3 more rounds = 6 uninterrupted rounds, bit for bit.
  JobRef b(job_create("nlhe_mccfr", st));
  CHECK(b && b->build_from_file(full.string(), {"nlhe_mccfr", 3, Performance::kBalanced, ""}).ok());
  Progress pb = wait_for(*b.p, JobState::kReady);
  if (pb.state != JobState::kReady) std::printf("  resume failed: %s\n", pb.error.message.c_str());
  CHECK(pb.state == JobState::kReady);
  CHECK_EQ(pb.iteration, 3u);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 6;
  b->go(t);
  pb = wait_for(*b.p, JobState::kFinished);
  CHECK_EQ(pb.iteration, 6u);
  CHECK(b->save(cont.string(), SaveMode::kFull).status.ok());
  JobRef c(job_create("nlhe_mccfr", st));
  CHECK(run(*c.p, spot, "nlhe_mccfr", kDet, 6, 1).state == JobState::kFinished);
  CHECK(c->save(ref.string(), SaveMode::kFull).status.ok());
  const auto fc = me::read_preflop_header(cont.string());
  const auto fr = me::read_preflop_header(ref.string());
  for (const char* sec : {"strategy/preflop", "state/regrets", "state/averages"})
    CHECK(me::raw_section(fc, sec) == me::raw_section(fr, sec));
  CHECK(json::parse(fc.provenance_json).contains("parent_solution_id"));
  // The hold'em loader refuses the file, the variant loader a hold'em one.
  CHECK(me::open_preflop_solution(full.string(), st) == nullptr && st.code == Code::kFormat);
}

// G16: pushfold_exact refuses Omaha (build and estimate); nlhe_mccfr estimates with 16,432 classes.
TEST(pl8b_backend_refusals_and_estimate) {
  const std::string spot = hu_plo4();
  EngineOptions pf{"pushfold_exact", 1, Performance::kBalanced, ""};
  const Estimate ep = estimate(spot, pf);
  CHECK(ep.status.code == Code::kInvalidArgument && ep.status.location == "/game/variant");
  EngineOptions mc{"nlhe_mccfr", 1, Performance::kBalanced, ""};
  const Estimate em = estimate(spot, mc);
  CHECK(em.status.ok());
  CHECK_EQ(em.bytes, uint64_t(7098624));  // pl8.md §9.2: the HU pot tree's PLO4 store
  CHECK(json::parse(em.details_json)["preflop_classes"] == 16432);
  Status st;
  JobRef j(job_create("pushfold_exact", st));
  const Progress p = run(*j.p, spot, "pushfold_exact", "", 1);
  CHECK(p.state == JobState::kFailed);
  CHECK(p.error.message.find("hold'em") != std::string::npos);
  JobRef k(job_create("nlhe_mccfr", st));
  const Progress pk = run(*k.p, spot, "nlhe_mccfr", R"({"terminal_model":"independent_classes"})", 1);
  CHECK(pk.state == JobState::kFailed);
  // The engine lists the variants and limits it solves.
  for (const EngineInfo& e : engines()) {
    if (e.id == "nlhe_mccfr") {
      CHECK(e.caps.variants == (StringVec{"nlhe", "plo4", "plo5", "plo6"}));
      CHECK(e.caps.limits == (StringVec{"nl", "pl"}));
    }
    if (e.id == "pushfold_exact") CHECK(e.caps.variants == StringVec{"nlhe"} && e.caps.limits == (StringVec{"nl", "pl"}));
  }
}

// pl8.md §10.10: a weighted PLO4 range (the dense-weight and class-weight path of the spot loader); the summary rows
// of a save and the line frequencies of a query (both walk the reach along the tree in place) equal the class rows'
// weighted sums node by node.
TEST(pl8b_backend_weighted_range_and_reach_views) {
  json sj = pl8test::spot("plo4", "pl", {10000, 10000}, pl8test::pot_rules());
  sj["seats"][0]["range"] = "AA**";
  const std::string spot = sj.dump();
  auto b = direct(spot, kDet, 2, 2);
  const NodeView root = b->node({"-", kStrategy});
  CHECK(root.status.ok());
  CHECK_EQ(root.seat_combos.size(), size_t(2));
  // AA**: two aces 6 x C(48, 2), three 4 x 48, four 1.
  if (root.seat_combos.size() == 2) {
    CHECK_EQ(root.seat_combos[0], 6961.0);
    CHECK_EQ(root.seat_combos[1], 270725.0);
  }
  const fs::path pre = scratch("plo4_weighted_pre.gsol");
  CHECK(b->save(pre.string(), SaveMode::kPreflopOnly, gs::session::SaveContext{}).status.ok());
  const json sum = json::parse(me::read_preflop_header(pre.string()).summary_preflop_json);
  CHECK(sum["nodes"].size() == 12);
  int checked = 0, deep = 0;
  for (const json& nd : sum["nodes"]) {
    const std::string path = nd["path"].get<std::string>();
    Status s;
    const me::ClassRows cr = me::variant_class_rows(*b, path, s);
    CHECK(s.ok());
    if (!s.ok()) continue;
    double tot = 0;
    std::vector<double> f(size_t(cr.actions), 0.0);
    for (uint32_t c = 0; c < cr.classes; ++c) {
      if (!(cr.weight[c] > 0)) continue;
      tot += cr.weight[c];
      for (int a = 0; a < cr.actions; ++a) f[size_t(a)] += cr.weight[c] * cr.rows[size_t(c) * size_t(cr.actions) + size_t(a)];
    }
    CHECK_NEAR(nd["seat_combos"].get<double>(), tot, 1e-9 * std::max(tot, 1.0));
    for (int a = 0; a < cr.actions; ++a)
      CHECK_NEAR(nd["action_freq"][size_t(a)].get<double>(), tot > 0 ? f[size_t(a)] / tot : 0.0, 1e-12);
    // The line frequency: the product of the taken actions' frequencies along the line.
    const LineResult ln = b->line(path);
    CHECK(ln.status.ok());
    double want = 1;
    for (size_t i = 0; i + 1 < ln.nodes.size(); ++i)
      if (ln.nodes[i].taken >= 0) want *= ln.nodes[i].action_freq[size_t(ln.nodes[i].taken)];
    const NodeView nv = b->node({path, kStrategy | kLineFreq});
    CHECK_NEAR(nv.header.line_freq, want, 1e-12);
    deep += ln.nodes.size() >= 4;
    ++checked;
  }
  CHECK_EQ(checked, 12);
  CHECK(deep > 0);
}

// pl8.md §10.10: a PLO5 job (134,459 classes) trains, saves Full with game plo5_preflop, and reopens.
TEST(pl8b_backend_plo5_save_and_open) {
  const std::string spot = pl8test::spot("plo5", "pl", {10000, 10000}, pl8test::pot_rules()).dump();
  Status st;
  JobRef j(job_create("nlhe_mccfr", st));
  const Progress p = run(*j.p, spot, "nlhe_mccfr", kDet, 1);
  if (p.state != JobState::kFinished) std::printf("  plo5: %s\n", p.error.message.c_str());
  CHECK(p.state == JobState::kFinished);
  SolRef s(j->solution());
  CHECK(bool(s));
  if (!s) return;
  CHECK(s->capabilities().variants == StringVec{"plo5"});
  const fs::path full = scratch("plo5_full.gsol");
  CHECK(j->save(full.string(), SaveMode::kFull).status.ok());
  const me::PreflopFile f = me::read_preflop_header(full.string());
  CHECK(f.game == "plo5_preflop");
  CHECK_EQ(f.classes, 134459u);
  CHECK(json::parse(f.hand_space_json)["variant"] == "plo5");
  SolRef o(solution_open(full.string(), kLoadDefault, st));
  CHECK(bool(o) && st.ok());
  if (!o) return;
  CHECK(o->capabilities().variants == StringVec{"plo5"});
  CHECK(o->capabilities().resumable);
  const NavResult x = s->navigate({"-", kStrategy}), y = o->navigate({"-", kStrategy});
  CHECK(x.status.ok() && y.status.ok());
  CHECK(!y.node.seat_combos.empty() && y.node.seat_combos[0] == 2598960.0);  // C(52, 5)
  CHECK(x.node.action_freq.size() == y.node.action_freq.size());
  for (size_t i = 0; i < x.node.action_freq.size() && i < y.node.action_freq.size(); ++i)
    CHECK_NEAR(x.node.action_freq[i], y.node.action_freq[i], 1e-6);
}

// pl8.md §10.10: pushfold_exact lists pot-limit and solves a heads-up pot-limit hold'em spot (flop roots as leaves).
TEST(pl8b_backend_pushfold_pot_limit) {
  const std::string spot = pl8test::spot("nlhe", "pl", {1000, 1000}, pl8test::pot_rules()).dump();
  const EngineOptions pf{"pushfold_exact", 1, Performance::kBalanced, ""};
  const Estimate e = estimate(spot, pf);
  CHECK(e.status.ok());
  Status st;
  JobRef j(job_create("pushfold_exact", st));
  const Progress p = run(*j.p, spot, "pushfold_exact", "", 20, 1);
  if (p.state != JobState::kFinished) std::printf("  pushfold pl: %s\n", p.error.message.c_str());
  CHECK(p.state == JobState::kFinished);
  const Metric* nc = metric(p.metrics, "nashconv_mbb");
  const Metric* e0 = metric(p.metrics, "ev_seat0");
  const Metric* e1 = metric(p.metrics, "ev_seat1");
  CHECK(nc && std::isfinite(nc->value) && nc->value >= 0);
  CHECK(e0 && e1 && std::abs(e0->value + e1->value) < 1e-3);  // mbb: a zero-sum game, no rake
  if (nc) std::printf("  pushfold_exact, 10 bb pot-limit, 20 iterations: nashconv %.2f mbb\n", nc->value);
  SolRef s(j->solution());
  CHECK(bool(s));
  if (s) CHECK(s->capabilities().variants == StringVec{"nlhe"} && s->capabilities().limits == StringVec{"pl"});
}
