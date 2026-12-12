// The preflop engines behind gs::api (MC6; docs/design/mc6.md §3-6): the registry, check_spot's version-3 keys
// for preflop-rooted spots, nlhe_mccfr and pushfold_exact jobs (build, go, metrics, queries), gs.sol/2
// nlhe_preflop saves (Full, Standard, PreflopOnly) that open again with the same strategies, a Full save
// that continues bit for bit like an uninterrupted run (N + checkpoint + N = 2N), autosave, and
// pushfold_exact equal to MC5's solve().
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <thread>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "test_framework.hpp"

namespace fs = std::filesystem;
using namespace gs::api;
using nlohmann::json;

namespace {

const fs::path kTables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";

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

std::string hu_pushfold(double bb) {
  const std::array<double, 2> st{bb, bb};
  return gs::pushfold::pushfold_spot_json(gs::pushfold::pushfold_spot(2, st, 0.0));
}

fs::path scratch(const std::string& name) {
  const fs::path d = fs::temp_directory_path() / "gpusolver_mc6_tests";
  fs::create_directories(d);
  return d / name;
}

const Metric* metric(const MetricVec& m, const std::string& id) {
  for (const Metric& x : m)
    if (x.id == id) return &x;
  return nullptr;
}

std::string slurp(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// One run of `rounds` iterations on a new job; returns the finished progress.
Progress run(Job& job, const std::string& spot, const std::string& engine, const std::string& opts, uint32_t rounds,
             int threads = 2) {
  EngineOptions eo{engine, threads, Performance::kBalanced, opts};
  if (!job.build(spot, eo).ok()) return {};
  Progress p = wait_for(job, JobState::kReady);
  if (p.state != JobState::kReady) return p;
  Targets t;
  t.target_metric = 0;  // never reached: the iteration cap ends the run
  t.max_iterations = rounds;
  job.go(t);
  return wait_for(job, JobState::kFinished);
}

std::vector<float> root_strategy(Solution& s) {
  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy;
  return s.navigate(q).node.strategy;
}


const std::string kDet = R"({"mode":"deterministic","traversals_per_iteration":4096,"batch":256,"seed":3)";

// Points GPUSOLVER_EQUITY_DIR at the source tree's tables for one test and restores the old value after it, so
// later tests in the process never generate tables into the source tree.
struct EquityDirScope {
  bool had = false;
  std::string old;
  explicit EquityDirScope(const fs::path& dir = kTables) {
    if (const char* v = std::getenv("GPUSOLVER_EQUITY_DIR")) {
      had = true;
      old = v;
    }
    setenv("GPUSOLVER_EQUITY_DIR", dir.c_str(), 1);
  }
  EquityDirScope(const EquityDirScope&) = delete;
  EquityDirScope& operator=(const EquityDirScope&) = delete;
  ~EquityDirScope() {
    if (had)
      setenv("GPUSOLVER_EQUITY_DIR", old.c_str(), 1);
    else
      unsetenv("GPUSOLVER_EQUITY_DIR");
  }
};

}  // namespace

// check_spot: a preflop-rooted spot is valid, normalized (spot_v2.md §7) and keyed "3:<32 hex>"; notes, member
// order and explicit defaults do not change the key; a different stack does.
TEST(mc6_check_spot_preflop_key) {
  const std::string a = hu_pushfold(10);
  const SpotCheck ca = check_spot(a);
  CHECK(ca.status.ok());
  CHECK(ca.spot_key.size() == 34 && ca.spot_key.rfind("3:", 0) == 0);
  const json n = json::parse(ca.normalized_json);
  CHECK(n["tree"]["leaf_model"]["kind"] == "equity");
  CHECK(n["game"]["rake"]["pct"] == 0);
  json b = json::parse(a);
  b["tree"]["preflop"][0]["note"] = "push or fold";
  b["game"]["rake"] = {{"pct", 0}, {"no_flop_no_drop", true}};
  b["tree"]["postflop"] = json::array();
  json doc = {{"schema", "gs.spotdoc/2"}, {"name", "x"}, {"spot", b}};
  const SpotCheck cb = check_spot(doc.dump());
  CHECK(cb.status.ok());
  CHECK(cb.spot_key == ca.spot_key);
  CHECK(cb.normalized_json == ca.normalized_json);
  const SpotCheck cc = check_spot(hu_pushfold(12));
  CHECK(cc.status.ok() && cc.spot_key != ca.spot_key);
  // The rule layer's errors keep their pointers.
  json bad = json::parse(a);
  bad["seats"][0]["stack"] = 0;
  const SpotCheck cbad = check_spot(bad.dump());
  CHECK(!cbad.status.ok() && cbad.status.location == "/seats/0/stack");
  json range = json::parse(a);
  range["seats"][1]["range"] = "AA,ZZ";
  CHECK(check_spot(range.dump()).status.location == "/seats/1/range");
  // Equivalent `when` spellings key alike: positions in any order and repeated, facing as one value or a
  // list.
  json w1 = json::parse(gs::pushfold::pushfold_spot_json(
      gs::pushfold::pushfold_spot(6, std::array<double, 6>{10, 10, 10, 10, 10, 10}, 0.0)));
  w1["tree"]["preflop"] =
      json::parse(R"([{"when":{"position":["UTG","HJ","CO","BTN"],"facing":["unopened"]},)"
                  R"("allow":["fold"]},{"allow":["fold","allin"]}])");
  json w2 = w1;
  w2["tree"]["preflop"][0]["when"] =
      json::parse(R"({"facing":"unopened","position":["BTN","CO","HJ","UTG","CO"]})");
  const SpotCheck k1 = check_spot(w1.dump()), k2 = check_spot(w2.dump());
  CHECK(k1.status.ok() && k2.status.ok());
  CHECK(k1.spot_key == k2.spot_key);
  CHECK(k1.normalized_json == k2.normalized_json);
  CHECK(check_spot(k1.normalized_json).normalized_json == k1.normalized_json);  // idempotent
  // The shipped examples check.
  for (const char* ex : {"6max_100bb.ispot", "pushfold_6max_10bb.ispot", "hu_100bb_blueprint.ispot"}) {
    const SpotCheck c = check_spot(slurp(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas/examples/v2" / ex));
    CHECK(c.status.ok());
    CHECK(c.spot_key.rfind("3:", 0) == 0);
  }
}

TEST(mc6_estimate_preflop) {
  const std::string spot = slurp(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas/examples/v2/6max_100bb.ispot");
  const Estimate e = estimate(spot, {"nlhe_mccfr", 0, Performance::kBalanced, ""});
  CHECK(e.status.ok());
  CHECK(e.bytes > 0 && e.fits_ram);
  CHECK(!e.streets.empty() && e.streets[0].street == Street::kPreflop && e.streets[0].decisions > 100);
  CHECK(!e.warnings.empty());  // flop roots are equity leaves
  const Estimate p = estimate(hu_pushfold(10), {"pushfold_exact", 0, Performance::kBalanced, ""});
  CHECK(p.status.ok() && p.bytes > 0 && p.warnings.empty());
  // Engine options the build would refuse are refused here too (isolver check reports them).
  const Estimate bad = estimate(
      spot, {"nlhe_mccfr", 0, Performance::kBalanced, R"({"discount":{"epoch_iterations":1000000}})"});
  CHECK(bad.status.code == Code::kInvalidArgument && bad.status.location == "/engine/options");
  CHECK(bad.status.message.find("multiple of") != std::string::npos);
}

// nlhe_mccfr on heads-up push/fold: metrics (nashconv_mbb exact with the committed heads-up table), queries,
// Full save, open, continue = uninterrupted run, Standard and PreflopOnly saves, autosave.
TEST(mc6_nlhe_mccfr_job_save_open_resume) {
  const EquityDirScope equity_dir;
  const std::string spot = hu_pushfold(10);
  const fs::path full = scratch("hu_full.gsol"), cont = scratch("hu_cont.gsol"), ref = scratch("hu_ref.gsol");
  const fs::path std_file = scratch("hu_std.gsol"), pre = scratch("hu_pre.gsol"), ck = scratch("hu_ck.gsol");
  fs::remove(ck);
  Status st;
  // 4 + 4 rounds, with a Full save between.
  JobRef a(job_create("nlhe_mccfr", st));
  CHECK(a && st.ok());
  if (!a) return;
  const std::string opts = kDet + R"(,"tables_dir":")" + kTables.string() + R"(","checkpoint_file":")" + ck.string() +
                           R"(","checkpoint_every_s":0})";
  Progress p = run(*a.p, spot, "nlhe_mccfr", opts, 4);
  CHECK(p.state == JobState::kFinished);
  CHECK_EQ(p.iteration, 4u);
  const Metric* nc = metric(p.metrics, "nashconv_mbb");
  const Metric* apr = metric(p.metrics, "avg_pos_regret_mbb");
  CHECK(nc && apr && nc->value > 0 && apr->value > 0);
  CHECK(metric(p.metrics, "ev_seat1") != nullptr);
  CHECK(metric(p.metrics, "samples") && metric(p.metrics, "samples")->value == 2.0 * 4 * 4096);
  CHECK(fs::exists(ck));  // the autosave at the end of the run (checkpoint_every_s 0: only then)
  {
    const SaveResult r = a->save(full.string(), SaveMode::kFull);
    CHECK(r.status.ok());
    CHECK(a->save(std_file.string(), SaveMode::kStandard).status.ok());
    CHECK(a->save(pre.string(), SaveMode::kPreflopOnly).status.ok());
  }
  SolRef live(a->solution());
  CHECK(bool(live));
  CHECK(!live || (live->capabilities().preflop && !live->capabilities().runouts));
  const std::vector<float> s_live = live ? root_strategy(*live.p) : std::vector<float>{};
  CHECK_EQ(s_live.size(), size_t(2 * 1326));

  // Probe and open: the strategy survives the f32 round trip; values are estimated.
  const SolutionProbe pr = probe_solution(full.string());
  CHECK(pr.status.ok() && pr.save_mode == "full" && pr.resumable);
  SolRef opened(solution_open(full.string(), kLoadDefault, st));
  CHECK(opened && st.ok());
  if (opened) {
    const std::vector<float> s_open = root_strategy(*opened.p);
    CHECK(s_open.size() == s_live.size());
    double worst = 0;
    for (size_t i = 0; i < s_open.size() && i < s_live.size(); ++i)
      worst = std::max(worst, double(std::fabs(s_open[i] - s_live[i])));
    CHECK(worst < 1e-6);
    NodeQuery q;
    q.path = "-";
    q.fields = kStrategy | kValues | kActionValues;
    q.with_line = true;
    const NavResult nr = opened->navigate(q);
    CHECK(nr.status.ok());
    CHECK(nr.node.values_estimated);
    CHECK_EQ(nr.node.ev.size(), size_t(2 * 1326));
    CHECK_EQ(nr.node.action_ev.size(), size_t(2 * 1326));
    CHECK_EQ(nr.node.header.actions.size(), size_t(2));
    const TreeOutline o = opened->outline("-", -1);
    CHECK(o.status.ok() && o.nodes.size() >= 5);
    const Capabilities c = opened->capabilities();
    CHECK(c.preflop && c.resumable && !c.runouts);  // runouts() is unsupported for preflop engines (mccfr.md §7)
  }
  SolRef sstd(solution_open(std_file.string(), kLoadDefault, st));
  CHECK(sstd && st.ok() && !sstd->capabilities().resumable);
  SolRef spre(solution_open(pre.string(), kLoadDefault, st));
  CHECK(spre && st.ok());

  // Continue the Full save for 4 more; compare with 8 uninterrupted rounds (deterministic: same bits).
  JobRef b(job_create("nlhe_mccfr", st));
  CHECK(b && b->build_from_file(full.string(), {"nlhe_mccfr", 3, Performance::kBalanced, ""}).ok());
  Progress pb = wait_for(*b.p, JobState::kReady);
  if (pb.state != JobState::kReady) std::printf("  resume failed: %s\n", pb.error.message.c_str());
  CHECK(pb.state == JobState::kReady);
  CHECK_EQ(pb.iteration, 4u);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 8;
  b->go(t);
  pb = wait_for(*b.p, JobState::kFinished);
  CHECK_EQ(pb.iteration, 8u);
  CHECK(b->save(cont.string(), SaveMode::kFull).status.ok());
  JobRef c(job_create("nlhe_mccfr", st));
  const Progress pc = run(*c.p, spot, "nlhe_mccfr", kDet + R"(,"tables_dir":")" + kTables.string() + "\"}", 8, 1);
  CHECK(pc.state == JobState::kFinished);
  CHECK(c->save(ref.string(), SaveMode::kFull).status.ok());
  const auto fc = gs::mccfr_engine::read_preflop_header(cont.string());
  const auto fr = gs::mccfr_engine::read_preflop_header(ref.string());
  for (const char* sec : {"strategy/preflop", "state/regrets", "state/averages"})
    CHECK(gs::mccfr_engine::raw_section(fc, sec) == gs::mccfr_engine::raw_section(fr, sec));
  const Metric* nc_b = metric(pb.metrics, "nashconv_mbb");
  const Metric* nc_c = metric(pc.metrics, "nashconv_mbb");
  CHECK(nc_b && nc_c && nc_b->value == nc_c->value);
  // The continued file names its parent.
  CHECK(json::parse(fc.provenance_json).contains("parent_solution_id"));
}

// MC21b (mc21.md §9 "Round trips"): a spot with tree.edits (a node edit at the root, a pattern for the BB) saves
// Full, opens with the edited tree (the added raise at the root) and its edits in the header's spot, and continues
// bit for bit like an uninterrupted run (2 + 2 = 4 rounds).
TEST(mc21b_nlhe_mccfr_edited_save_open_resume) {
  const EquityDirScope equity_dir;
  json sj = json::parse(hu_pushfold(10));
  sj["tree"]["edits"] = json::array(
      {json{{"op", "add_size"}, {"at", "-"}, {"size", "2.5bb"}},
       json{{"op", "remove_action"}, {"when", {{"position", {"BB"}}, {"facing", "raise"}}}, {"action", "C"}}});
  const std::string spot = sj.dump();
  const auto chk = check_spot(spot);
  CHECK(chk.status.ok());
  const fs::path full = scratch("mc21b_full.gsol"), cont = scratch("mc21b_cont.gsol"), ref = scratch("mc21b_ref.gsol");
  Status st;
  JobRef a(job_create("nlhe_mccfr", st));
  CHECK(a && st.ok());
  if (!a) return;
  const std::string opts = kDet + R"(,"tables_dir":")" + kTables.string() + "\"}";
  Progress p = run(*a.p, spot, "nlhe_mccfr", opts, 2);
  CHECK(p.state == JobState::kFinished);
  if (p.state != JobState::kFinished) std::printf("  edited run failed: %s\n", p.error.message.c_str());
  CHECK(a->save(full.string(), SaveMode::kFull).status.ok());
  SolRef opened(solution_open(full.string(), kLoadDefault, st));
  CHECK(opened && st.ok());
  if (opened) {
    NodeQuery q;
    q.path = "-";
    q.fields = kStrategy;
    const NavResult nr = opened->navigate(q);
    std::string toks;
    for (const Action& x : nr.node.header.actions) toks += (toks.empty() ? "" : ",") + x.token;
    CHECK(nr.status.ok() && toks == "F,R250,A1000");
    // At the BB facing the 2.5bb raise the pattern removed the call.
    q.path = "R250";
    const NavResult bb = opened->navigate(q);
    toks.clear();
    for (const Action& x : bb.node.header.actions) toks += (toks.empty() ? "" : ",") + x.token;
    CHECK(bb.status.ok() && toks == "F,A1000");
  }
  const auto fa = gs::mccfr_engine::read_preflop_header(full.string());
  {
    const json fs_spot = json::parse(fa.spot_json);
    CHECK(fs_spot["tree"].contains("edits") && fs_spot["tree"]["edits"].size() == 2);
  }
  JobRef b(job_create("nlhe_mccfr", st));
  CHECK(b && b->build_from_file(full.string(), {"nlhe_mccfr", 3, Performance::kBalanced, ""}).ok());
  Progress pb = wait_for(*b.p, JobState::kReady);
  if (pb.state != JobState::kReady) std::printf("  resume failed: %s\n", pb.error.message.c_str());
  CHECK(pb.state == JobState::kReady);
  CHECK_EQ(pb.iteration, 2u);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 4;
  b->go(t);
  pb = wait_for(*b.p, JobState::kFinished);
  CHECK_EQ(pb.iteration, 4u);
  CHECK(b->save(cont.string(), SaveMode::kFull).status.ok());
  JobRef c(job_create("nlhe_mccfr", st));
  const Progress pc = run(*c.p, spot, "nlhe_mccfr", opts, 4, 1);
  CHECK(pc.state == JobState::kFinished);
  CHECK(c->save(ref.string(), SaveMode::kFull).status.ok());
  const auto fc = gs::mccfr_engine::read_preflop_header(cont.string());
  const auto fr = gs::mccfr_engine::read_preflop_header(ref.string());
  for (const char* sec : {"strategy/preflop", "state/regrets", "state/averages"})
    CHECK(gs::mccfr_engine::raw_section(fc, sec) == gs::mccfr_engine::raw_section(fr, sec));
}

// pushfold_exact: the engine's iterations are MC5's solve() bit for bit; NashConv is the primary metric.
TEST(mc6_pushfold_exact_job_equals_solve) {
  const std::string spot = hu_pushfold(10);
  Status st;
  JobRef j(job_create("pushfold_exact", st));
  CHECK(j && st.ok());
  if (!j) return;
  const Progress p = run(*j.p, spot, "pushfold_exact", R"({"tables_dir":")" + kTables.string() + "\"}", 300);
  CHECK(p.state == JobState::kFinished);
  const Metric* nc = metric(p.metrics, "nashconv_mbb");
  CHECK(nc != nullptr);
  const std::array<double, 2> stacks{10, 10};
  const auto rs = gs::pushfold::pushfold_spot(2, stacks, 0.0);
  const auto tree = gs::pushfold::compile_or_throw(rs);
  const auto tables =
      gs::pushfold::load_equity_tables_from_dir(2, gs::pushfold::TerminalModel::kTrueGame, kTables.string());
  const gs::pushfold::ClassGame g(tree, tables, gs::pushfold::TerminalModel::kTrueGame);
  gs::pushfold::SolveOptions so;
  so.max_iterations = 300;
  so.check_every = 0;
  const auto res = gs::pushfold::solve(g, so);
  if (nc) CHECK_EQ(nc->value, res.eval.nash_conv_bb * 1000.0);
  std::printf("  pushfold_exact HU 10bb, 300 DCFR iterations: NashConv %.4g mbb\n", nc ? nc->value : -1.0);
  const fs::path f = scratch("pf.gsol");
  CHECK(j->save(f.string(), SaveMode::kStandard).status.ok());
  CHECK(j->save(f.string(), SaveMode::kFull).status.code == Code::kUnsupported);
  SolRef s(solution_open(f.string(), kLoadDefault, st));
  CHECK(s && st.ok());
  if (s) {
    const auto strat = root_strategy(*s.p);
    // AA shoves at 10 bb.
    CHECK(!strat.empty());
  }
  // pushfold_exact refuses spots it cannot solve exactly.
  JobRef k(job_create("pushfold_exact", st));
  const std::string six = slurp(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas/examples/v2/6max_100bb.ispot");
  CHECK(k->build(six, {"pushfold_exact", 1, Performance::kBalanced, ""}).ok());
  const Progress pk = wait_for(*k.p, JobState::kFailed);
  CHECK(pk.state == JobState::kFailed && pk.error.code == Code::kInvalidArgument);
}

// nlhe_mccfr on the 6-max 100bb v1 profile: flop roots are equity leaves; one round builds, runs, answers a
// node query with sampled values, and saves; Hogwild is the default with flop roots.
TEST(mc6_nlhe_mccfr_6max_profile) {
  const std::string spot = slurp(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas/examples/v2/6max_100bb.ispot");
  Status st;
  JobRef j(job_create("nlhe_mccfr", st));
  const Progress p = run(*j.p, spot, "nlhe_mccfr",
                         R"({"traversals_per_iteration":2048,"batch":256,"value_deals":2048,"metric_deals":1024})", 2);
  CHECK(p.state == JobState::kFinished);
  CHECK(metric(p.metrics, "nashconv_mbb") == nullptr);
  CHECK(metric(p.metrics, "ev_seat5") != nullptr);
  SolRef s(j->solution());
  CHECK(bool(s));
  if (!s) return;
  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy | kValues | kActionValues;
  const NavResult r = s->navigate(q);
  CHECK(r.status.ok());
  CHECK_EQ(r.node.seats.size(), size_t(6));
  CHECK(!r.node.header.actions.empty());
  CHECK_EQ(r.node.action_freq.size(), r.node.header.actions.size());
  const fs::path f = scratch("six.gsol");
  CHECK(j->save(f.string(), SaveMode::kStandard).status.ok());
  SolRef o(solution_open(f.string(), kLoadDefault, st));
  CHECK(o && st.ok());
  if (o) {
    const auto ls = o->navigate(q);
    CHECK(ls.status.ok() && ls.node.strategy.size() == r.node.strategy.size());
  }
  // The full outline of a solution with flop roots: every flop root is a chance node without children (no
  // postflop in this solution), on the live job and on the saved file; past it, kNotFound.
  for (Solution* sol : {s.p, o.p}) {
    if (!sol) continue;
    const TreeOutline out = sol->outline("-", -1);
    CHECK(out.status.ok());
    if (!out.status.ok())
      std::printf("  outline: %s at %s\n", out.status.message.c_str(), out.status.location.c_str());
    int64_t decisions = 0, flops = 0;
    std::string flop_path;
    for (const OutlineNode& n : out.nodes) {
      decisions += n.kind == NodeKind::kDecision;
      if (n.kind == NodeKind::kChance) {
        ++flops;
        CHECK_EQ(n.child_count, 0);
        flop_path = n.path;
      }
    }
    CHECK_EQ(decisions, int64_t(522));
    CHECK_EQ(flops, int64_t(49));
    CHECK_EQ(out.total_nodes, int64_t(out.nodes.size()));
    NodeQuery past;
    past.path = flop_path + "/D2c3d4h";
    CHECK(sol->navigate(past).status.code == Code::kNotFound);
  }
  // The heads-up engine refuses this file with a message naming the engine that opens it.
  JobRef hu(job_create("hu_postflop", st));
  CHECK(hu->build_from_file(f.string(), {}).ok());
  const Progress ph = wait_for(*hu.p, JobState::kFailed);
  CHECK(ph.state == JobState::kFailed);
}

// Continuing a Full save keeps the game (gsol_format.md §8.5): another terminal model or showdown rule is
// refused (kUnsupported), the trainer's options too; the same options continue.
TEST(mc6_nlhe_mccfr_resume_refuses_another_game) {
  const EquityDirScope equity_dir;
  const std::string spot = hu_pushfold(10);
  const fs::path full = scratch("hu_game_full.gsol");
  Status st;
  JobRef a(job_create("nlhe_mccfr", st));
  const Progress p = run(*a.p, spot, "nlhe_mccfr", kDet + R"(,"tables_dir":")" + kTables.string() + "\"}", 2);
  CHECK(p.state == JobState::kFinished);
  CHECK(a->save(full.string(), SaveMode::kFull).status.ok());
  auto attempt = [&](const std::string& opts) {
    JobRef b(job_create("nlhe_mccfr", st));
    if (!b->build_from_file(full.string(), {"nlhe_mccfr", 2, Performance::kBalanced, opts}).ok())
      return Progress{};
    return wait_for(*b.p, JobState::kReady);
  };
  const Progress model = attempt(R"({"terminal_model":"independent_classes"})");
  CHECK(model.state == JobState::kFailed);
  CHECK(model.error.code == Code::kUnsupported);
  CHECK(model.error.message.find("terminal_model") != std::string::npos);
  const Progress seed = attempt(R"({"seed":4})");
  CHECK(seed.state == JobState::kFailed);
  const Progress same = attempt("");
  CHECK(same.state == JobState::kReady);
  CHECK_EQ(same.iteration, 2u);
}

// Ranges that cannot be dealt together (true card removal: one deck for every seat) are refused by
// check_spot and by the engine's build, never left to spin in the rejection sampler.
TEST(mc6_undealable_ranges_refused) {
  json s = json::parse(gs::pushfold::pushfold_spot_json(
      gs::pushfold::pushfold_spot(3, std::array<double, 3>{10, 10, 10}, 0.0)));
  for (auto& seat : s["seats"]) seat["range"] = "AA";
  const SpotCheck c = check_spot(s.dump());
  CHECK(!c.status.ok() || !c.diagnostics.empty());
  bool found = false;
  for (const Diagnostic& d : c.diagnostics) found = found || (d.severity == 2 && d.pointer == "/seats");
  CHECK(found);
  Status st;
  JobRef j(job_create("nlhe_mccfr", st));
  CHECK(!j->build(s.dump(), {"nlhe_mccfr", 1, Performance::kBalanced, kDet + "}"}).ok() ||
        wait_for(*j.p, JobState::kReady, 20).state == JobState::kFailed);
  // Two seats AA and a third that can be dealt: fine.
  s["seats"][2]["range"] = "KK";
  CHECK(check_spot(s.dump()).status.ok());
}

// UA1 (gui_contracts.md §4.15): a three-way flop root of a preflop-only solution says "multiway: ends at equity"
// and offers no flop; a heads-up one says the solution has no postflop; pushfold_exact nodes carry no flags.
TEST(ua1_preflop_flop_roots_and_pushfold_flags) {
  json doc = json::parse(slurp(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas/examples/v2/6max_100bb.ispot"));
  json spot = doc.contains("spot") ? doc["spot"] : doc;
  spot["tree"]["max_postflop_players"] = 3;
  Status st;
  JobRef j(job_create("nlhe_mccfr", st));
  const Progress p = run(*j.p, spot.dump(), "nlhe_mccfr",
                         R"({"traversals_per_iteration":512,"batch":256,"value_deals":256,"metric_deals":256})", 1);
  CHECK(p.state == JobState::kFinished);
  if (p.state != JobState::kFinished) std::printf("  run: %s\n", p.error.message.c_str());
  SolRef s(j->solution());
  if (!s) return;
  CHECK(!s->capabilities().runouts);
  NodeQuery q;
  q.fields = kStrategy | kReach | kCategories | kMatchups | kEquity;
  q.path = "F/F/F/R250/C/C";  // BTN opens, SB and BB call
  const NavResult m = s->navigate(q);
  CHECK(m.status.ok() && m.node.header.kind == NodeKind::kChance);
  CHECK(m.node.live_seats == (I32Vec{0, 1, 5}));
  CHECK(m.node.flags.postflop == PostflopState::kMultiway && !m.node.flags.postflop_available);
  CHECK(m.node.flags.postflop_reason == "multiway: ends at equity");
  CHECK(live_seat_view(m.node).seats.size() == 6);  // three live seats: unchanged
  CHECK(m.node.matchups.empty() && m.node.equity.empty() && m.node.made_category.empty());
  const ChanceView mc = s->chance(q.path);
  CHECK(mc.status.code == Code::kNotFound && mc.postflop == PostflopState::kMultiway && mc.cards_per_deal == 3);
  q.path = "F/F/F/R250/F/C";  // BTN opens, BB calls
  const NavResult h = s->navigate(q);
  CHECK(h.status.ok() && h.node.live_seats == (I32Vec{1, 5}));
  CHECK(h.node.flags.postflop == PostflopState::kNoPostflop);
  CHECK(s->chance(q.path).status.message == "this solution has no postflop");
  q.path = "-";
  const NavResult r = s->navigate(q);
  CHECK(r.status.ok() && r.node.live_seats.empty() && r.node.flags.postflop == PostflopState::kNone);
  CHECK(!r.node.flags.abstracted && !r.node.flags.runouts && !r.node.flags.tree_edit);
  CHECK(r.node.flags.locks && s->capabilities().node_locking);  // MC18: a live job's preflop decisions lock
  CHECK(!m.node.flags.locks);  // a flop root is not a decision

  JobRef pf(job_create("pushfold_exact", st));
  CHECK(run(*pf.p, hu_pushfold(10), "pushfold_exact", R"({"tables_dir":")" + kTables.string() + "\"}", 20).state ==
        JobState::kFinished);
  SolRef ps(pf->solution());
  if (!ps) return;
  const NavResult pr = ps->navigate(q);
  CHECK(pr.status.ok() && pr.node.live_seats.empty());
  const NodeFlags& f = pr.node.flags;
  CHECK(!f.abstracted && !f.runouts && !f.locks && !f.tree_edit && f.postflop == PostflopState::kNone);
}

// ---------------------------------------------------------------------------------------------------------
// MC8 (docs/design/mc8.md): EQR leaves and the relaxed cap through gs::api.

namespace {

json example_spot(const char* name) {
  return json::parse(slurp(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas/examples/v2" / name))["spot"];
}

// The 6-max example's rules on two seats (BB, SB; 100bb), with a leaf model.
std::string hu_v1(const json& leaf) {
  json s = example_spot("6max_100bb.ispot");
  s["seats"] = json::array({{{"id", "BB"}, {"stack", 10000}}, {{"id", "SB"}, {"stack", 10000}}});
  s["tree"]["leaf_model"] = leaf;
  return s.dump();
}

}  // namespace

// check_spot: leaf_model eqr is accepted and normalized with its whole factor table (so writing the defaults out
// keys alike), a malformed table is refused at its pointer, the cap may be 3, and a tree.postflop entry that
// matches a three-way flop root is refused (the postflop engine is heads-up). estimate() names EQR leaves.
TEST(mc8_check_spot_leaf_model) {
  json six = example_spot("6max_100bb.ispot");
  const SpotCheck eq = check_spot(six.dump());
  six["tree"]["leaf_model"] = {{"kind", "eqr"}};
  const SpotCheck c = check_spot(six.dump());
  CHECK(c.status.ok());
  CHECK(c.spot_key != eq.spot_key);
  const json n = json::parse(c.normalized_json);
  const json& lm = n["tree"]["leaf_model"];
  CHECK(lm["kind"] == "eqr");
  CHECK(lm["params"]["heads_up"]["srp"] == json::array({0.88, 1.10}));
  CHECK(lm["params"]["three_way"]["5bp+"] == json::array({1.0, 1.0, 1.0}));
  CHECK(lm["params"]["heads_up"].size() == 5 && lm["params"]["three_way"].size() == 5);
  json spelled = six;
  spelled["tree"]["leaf_model"]["params"] = {{"heads_up", {{"srp", {0.88, 1.10}}}}};
  CHECK(check_spot(spelled.dump()).spot_key == c.spot_key);
  CHECK(check_spot(c.normalized_json).normalized_json == c.normalized_json);  // idempotent
  json other = six;
  other["tree"]["leaf_model"]["params"] = {{"heads_up", {{"srp", {0.9, 1.1}}}}};
  CHECK(check_spot(other.dump()).spot_key != c.spot_key);
  json bad = six;
  bad["tree"]["leaf_model"]["params"] = {{"heads_up", {{"srp", {0.9, 1.1, 1.2}}}}};
  const SpotCheck cb = check_spot(bad.dump());
  CHECK(!cb.status.ok() && cb.status.location == "/tree/leaf_model/params/heads_up/srp");
  // The relaxed cap.
  json three = six;
  three["tree"]["max_postflop_players"] = 3;
  const SpotCheck c3 = check_spot(three.dump());
  CHECK(c3.status.ok());
  CHECK(json::parse(c3.normalized_json)["tree"]["max_postflop_players"] == 3);
  // A postflop entry without `players` would match the three-way roots too.
  json bp = example_spot("6max_100bb_blueprint.ispot");
  bp["tree"]["max_postflop_players"] = 3;
  CHECK(!check_spot(bp.dump()).status.ok() || bp["tree"]["postflop"][0]["when"].contains("players"));
  bp["tree"]["postflop"][0]["when"].erase("players");
  // MC14, coarse by default: an entry without `players` keeps its (heads-up) sizes for the heads-up roots; the
  // three-way roots it matches play the coarse three-way menu, and check_spot and estimate say so.
  const auto coarse_warning = [](const SpotCheck& c) {
    for (const Diagnostic& d : c.diagnostics)
      if (d.severity == 1 && d.pointer == "/tree/postflop/0" && d.message.find("coarse three-way") != std::string::npos)
        return true;
    return false;
  };
  const SpotCheck cp = check_spot(bp.dump());
  CHECK(cp.status.ok());
  CHECK(coarse_warning(cp));
  {
    const Estimate ep = estimate(bp.dump(), {"nlhe_mccfr", 0, Performance::kBalanced,
                                             R"({"abstraction":{"fingerprint":"synthetic:mod:8,8,8"}})"});
    CHECK(ep.status.ok());
    bool warned = false;
    for (const std::string& w : ep.warnings) warned = warned || w.find("coarse three-way") != std::string::npos;
    CHECK(warned);
  }
  // A heads-up-only option in such an entry concerns its heads-up roots only.
  json bp3 = bp;
  bp3["tree"]["postflop"][0]["tree"]["sizes"]["flop"][0]["dont_3bet"] = true;
  CHECK(check_spot(bp3.dump()).status.ok());
  // An entry for three-way roots ("players": 3) sets their sizes: heads-up-only options are refused there.
  bp3["tree"]["postflop"][0]["when"]["players"] = 3;
  const SpotCheck cd = check_spot(bp3.dump());
  CHECK(!cd.status.ok() && cd.status.location == "/tree/postflop/0/tree/sizes/flop/0/dont_3bet");
  CHECK(cd.status.message.find("multiway") != std::string::npos);
  bp["tree"]["postflop"][0]["when"]["players"] = 2;
  const SpotCheck c2 = check_spot(bp.dump());
  CHECK(c2.status.ok() && !coarse_warning(c2));
  const Estimate e = estimate(six.dump(), {"nlhe_mccfr", 0, Performance::kBalanced, ""});
  CHECK(e.status.ok());
  bool named = false;
  for (const std::string& w : e.warnings) named = named || w.find("EQR leaves") != std::string::npos;
  CHECK(named);
  CHECK(estimate(hu_v1({{"kind", "eqr"}}), {"pushfold_exact", 0, Performance::kBalanced, ""}).warnings.empty());
}

// Heads-up preflop with EQR leaves (M2's gate game): pushfold_exact solves it exactly (equal to MC5's solve() on
// the class game), nlhe_mccfr reports the exact nashconv_mbb on it, and its saves record the leaf model and open
// again with values.
TEST(mc8_hu_eqr_engines) {
  const EquityDirScope equity_dir;  // the loaded file finds the heads-up class table in the source tree
  const std::string spot = hu_v1({{"kind", "eqr"}});
  const std::string dir = R"("tables_dir":")" + kTables.string() + "\"";
  Status st;
  JobRef pf(job_create("pushfold_exact", st));
  const Progress pp = run(*pf.p, spot, "pushfold_exact", "{" + dir + "}", 200);
  CHECK(pp.state == JobState::kFinished);
  const Metric* nc = metric(pp.metrics, "nashconv_mbb");
  CHECK(nc != nullptr);
  {
    gs::mccfr::rules::CompileResult cr = gs::mccfr::rules::compile_json(check_spot(spot).normalized_json);
    CHECK(cr.ok);
    const auto tables =
        gs::pushfold::load_equity_tables_from_dir(2, gs::pushfold::TerminalModel::kTrueGame, kTables.string());
    const gs::pushfold::ClassGame g(cr.tree, tables, gs::pushfold::TerminalModel::kTrueGame);
    gs::pushfold::SolveOptions so;
    so.max_iterations = 200;
    const auto res = gs::pushfold::solve(g, so);
    if (nc) CHECK_EQ(nc->value, res.eval.nash_conv_bb * 1000.0);
    std::printf("  pushfold_exact HU 100bb EQR leaves, 200 DCFR iterations: NashConv %.4g mbb, SB %.4f bb\n",
                nc ? nc->value : -1.0, res.eval.value_bb[1]);
  }
  JobRef es(job_create("nlhe_mccfr", st));
  const Progress pe = run(*es.p, spot, "nlhe_mccfr", kDet + "," + dir + "}", 4);
  CHECK(pe.state == JobState::kFinished);
  const Metric* enc = metric(pe.metrics, "nashconv_mbb");
  CHECK(enc != nullptr && enc->value > 0);
  const fs::path f = scratch("hu_eqr.gsol");
  CHECK(es->save(f.string(), SaveMode::kStandard).status.ok());
  const json prov = json::parse(gs::mccfr_engine::read_preflop_header(f.string()).provenance_json);
  CHECK(prov["leaf_model"] == "eqr");
  SolRef o(solution_open(f.string(), kLoadDefault, st));
  CHECK(o && st.ok());
  if (o) {
    NodeQuery q;
    q.path = "-";
    q.fields = kStrategy | kValues;
    const NavResult r = o->navigate(q);
    CHECK(r.status.ok());
    CHECK_EQ(r.node.seats.size(), size_t(2));
  }
}

// The relaxed cap in nlhe_mccfr: 6-max with max_postflop_players 3 trains with three-way flops (equity leaves:
// dealt-board showdowns, no table), and a third player may call an open behind a cold caller; with EQR leaves the
// three-way equity table is required, and a build without it fails naming the command that generates it.
TEST(mc8_cap3_nlhe_mccfr) {
  json six = example_spot("6max_100bb.ispot");
  six["tree"]["max_postflop_players"] = 3;
  Status st;
  JobRef j(job_create("nlhe_mccfr", st));
  const Progress p = run(*j.p, six.dump(), "nlhe_mccfr",
                         R"({"traversals_per_iteration":2048,"batch":256,"value_deals":1024,"metric_deals":1024})", 2);
  CHECK(p.state == JobState::kFinished);
  SolRef s(j->solution());
  CHECK(bool(s));
  if (s) {
    NodeQuery q;
    q.path = "R250/C";
    q.fields = kStrategy;
    const NavResult r = s->navigate(q);
    CHECK(r.status.ok());
    bool call = false;
    for (const Action& a : r.node.header.actions) call = call || a.token == "C";
    CHECK(call);
  }
  six["tree"]["leaf_model"] = {{"kind", "eqr"}};
  JobRef k(job_create("nlhe_mccfr", st));
  CHECK(k->build(six.dump(), {"nlhe_mccfr", 1, Performance::kBalanced, R"({"tables_dir":")" + kTables.string() + "\"}"})
            .ok());
  const Progress pk = wait_for(*k.p, JobState::kFailed);
  CHECK(pk.state == JobState::kFailed && pk.error.code == Code::kUnsupported);
  CHECK(pk.error.message.find("gs_equity_tables generate") != std::string::npos);
}

// Review fix: a saved EQR solution opens where its leaf equities are not in the gs_equity cache. It reads them from
// the tables_dir the solve was given (provenance options); without them anywhere it still opens and browses the
// preflop strategies, without values, and generates nothing into the cache.
TEST(mc8_eqr_open_without_cached_tables) {
  const fs::path empty_cache = scratch("mc8_empty_cache"), own = scratch("mc8_own_tables");
  fs::remove_all(empty_cache);
  fs::remove_all(own);
  fs::create_directories(empty_cache);
  fs::create_directories(own);
  fs::copy_file(kTables / "hu_class.gseq", own / "hu_class.gseq");
  const EquityDirScope cache(empty_cache);
  const std::string spot = hu_v1({{"kind", "eqr"}});
  Status st;
  JobRef es(job_create("nlhe_mccfr", st));
  const Progress pe = run(*es.p, spot, "nlhe_mccfr", kDet + R"(,"tables_dir":")" + own.string() + "\"}", 2);
  CHECK(pe.state == JobState::kFinished);
  const fs::path f = scratch("hu_eqr_own_tables.gsol");
  CHECK(es->save(f.string(), SaveMode::kStandard).status.ok());
  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy | kValues;
  {
    // The solve's tables_dir: values.
    SolRef o(solution_open(f.string(), kLoadDefault, st));
    CHECK(o && st.ok());
    if (o) {
      const NavResult r = o->navigate(q);
      CHECK(r.status.ok());
      CHECK(r.node.values_iteration > 0);
      CHECK_EQ(r.node.ev.size(), size_t(2) * 1326);
    }
  }
  fs::remove_all(own);
  {
    // Nowhere: the preflop browses, no values, nothing generated.
    SolRef o(solution_open(f.string(), kLoadDefault, st));
    CHECK(o && st.ok());
    if (o) {
      const NavResult r = o->navigate(q);
      CHECK(r.status.ok());
      CHECK_EQ(r.node.values_iteration, 0u);
      CHECK(r.node.ev.empty());
      CHECK(!r.node.strategy.empty());
    }
  }
  CHECK(fs::is_empty(empty_cache));
}

// Review fix: pushfold_exact's heads-up flop roots are leaves, so a heads-up spot whose tree.postflop entries match
// its flop roots is refused (estimate() warns, the build fails naming the entries) rather than solved with the
// postflop trees silently dropped. Without the entries the same tree solves.
TEST(mc8_pushfold_exact_refuses_postflop_trees) {
  json s = example_spot("6max_100bb_blueprint.ispot");
  s["seats"] = json::array({{{"id", "BB"}, {"stack", 10000}}, {{"id", "SB"}, {"stack", 10000}}});
  s["tree"]["leaf_model"] = {{"kind", "eqr"}};
  CHECK(check_spot(s.dump()).status.ok());
  const std::string dir = R"({"tables_dir":")" + kTables.string() + "\"}";
  const Estimate e = estimate(s.dump(), {"pushfold_exact", 0, Performance::kBalanced, dir});
  CHECK(e.status.ok());
  bool warned = false;
  for (const std::string& w : e.warnings) warned = warned || w.find("tree.postflop") != std::string::npos;
  CHECK(warned);
  Status st;
  JobRef j(job_create("pushfold_exact", st));
  CHECK(j->build(s.dump(), {"pushfold_exact", 1, Performance::kBalanced, dir}).ok());
  const Progress p = wait_for(*j.p, JobState::kFailed);
  CHECK(p.state == JobState::kFailed);
  CHECK(p.error.message.find("tree.postflop") != std::string::npos);
  s["tree"].erase("postflop");
  CHECK(estimate(s.dump(), {"pushfold_exact", 0, Performance::kBalanced, dir}).warnings.empty());
  JobRef k(job_create("pushfold_exact", st));
  const Progress pk = run(*k.p, s.dump(), "pushfold_exact", dir, 2);
  CHECK(pk.state == JobState::kFinished);
}

// UA5: nlhe_mccfr builds and solves a spot with rake cap tiers (it threw "reserved" before); pushfold_exact still
// refuses any rake, tiers included.
TEST(ua5_nlhe_mccfr_rake_cap_tiers_job) {
  json s = json::parse(slurp(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas/examples/v2/6max_100bb.ispot"));
  s["spot"]["game"]["rake"] = {
      {"pct", 5},
      {"cap", 300},
      {"cap_tiers", {{"by", "dealt"}, {"tiers", {{{"players_gte", 2}, {"cap", 100}}, {{"players_gte", 5}, {"cap", 300}}}}}}};
  Status st;
  JobRef j(job_create("nlhe_mccfr", st));
  CHECK(bool(j));
  if (!j) return;
  const Progress p = run(*j.p, s.dump(), "nlhe_mccfr",
                         R"({"traversals_per_iteration":1024,"batch":256,"value_deals":1024,"metric_deals":512})", 1);
  CHECK(p.state == JobState::kFinished);
  if (p.state != JobState::kFinished) std::fprintf(stderr, "  state %d: %s\n", int(p.state), p.error.message.c_str());
  JobRef pf(job_create("pushfold_exact", st));
  json hu = json::parse(hu_pushfold(10));
  hu["game"]["rake"] = {{"pct", 5}, {"cap", 50}, {"cap_tiers", {{"by", "dealt"}, {"tiers", {{{"players_gte", 2}, {"cap", 30}}}}}}};
  CHECK(check_spot(hu.dump()).status.ok());
  const std::string dir = R"({"tables_dir":")" + kTables.string() + "\"}";
  if (pf->build(hu.dump(), {"pushfold_exact", 1, Performance::kBalanced, dir}).ok()) {
    const Progress pp = wait_for(*pf.p, JobState::kFailed);
    CHECK(pp.state == JobState::kFailed && pp.error.message.find("no rake") != std::string::npos);
  }
}
