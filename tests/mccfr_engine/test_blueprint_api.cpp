// MC10: a blueprint behind gs::api: build with a (synthetic) abstraction, browse postflop nodes (NodeView per
// combo with buckets, ChanceView at turn and river, lines), save gs.sol/2 nlhe_blueprint (Full, Standard,
// PreflopOnly), reopen and browse the same strategies, continue a Full save bit for bit, estimate.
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
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/hand_categories.hpp"
#include "gsol/gsol.hpp"
#include "gsol/json.hpp"
#include "mccfr_engine/node_equity.hpp"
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
  // MC19: per combo standard errors with the values (present combos: finite, >= 0).
  CHECK(v.ev_se.size() == v.ev.size() && v.action_ev_se.size() == v.action_ev.size());
  for (int c = 0; c < gs::kNumCombos; ++c)
    if (v.present[size_t(c)]) CHECK(v.ev_se[size_t(c)] >= 0.f);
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

// ---------------------------------------------------------------------------------------------------------
// UA1 (docs/design/unified_app.md §3.2-§3.4, gui_contracts.md §4.15): node flags, live seats, matchups, equity and
// categories at blueprint nodes; a flop is offered only where the line goes on into postflop.
namespace {

constexpr uint32_t kAll = kStrategy | kReach | kValues | kActionValues | kEquity | kMatchups | kCategories;

// The showdown equity of `combo` against `opp` on `board`, pair by pair over every runout (ties half): the
// definition of nodeview.md §5 written out without sweeps or bins.
double brute_equity(const std::vector<gs::Card>& board, const float* opp, int combo) {
  const gs::CardMask bm = gs::mask_of(board), hm = gs::combo_mask(combo);
  if (hm & bm) return 0;
  std::vector<gs::Card> rest;
  for (int c = 0; c < gs::kNumCards; ++c)
    if (!(((bm | hm) >> c) & 1)) rest.push_back(gs::Card(c));
  double num = 0, den = 0;
  auto add = [&](gs::CardMask full) {
    const uint16_t hr = gs::hand_rank(full | hm);
    for (int o = 0; o < gs::kNumCombos; ++o) {
      const gs::CardMask om = gs::combo_mask(o);
      if (!(opp[o] > 0) || (om & (full | hm))) continue;
      const uint16_t orr = gs::hand_rank(full | om);
      den += opp[o];
      num += opp[o] * (hr > orr ? 1.0 : hr == orr ? 0.5 : 0.0);
    }
  };
  if (board.size() == 5) {
    add(bm);
  } else if (board.size() == 4) {
    for (gs::Card t : rest) add(bm | gs::card_bit(t));
  } else {
    for (size_t a = 0; a < rest.size(); ++a)
      for (size_t b = a + 1; b < rest.size(); ++b) add(bm | gs::card_bit(rest[a]) | gs::card_bit(rest[b]));
  }
  return den > 0 ? num / den : 0;
}

std::vector<gs::Card> board_of(const NodeView& v) {
  std::vector<gs::Card> b;
  for (int32_t c : v.header.board) b.push_back(gs::Card(c));
  return b;
}

// The heads-up equity / matchup invariants of a postflop node's live seats (s0, s1), against brute force for a
// spread of combos (`step`: every step-th present combo).
void check_live_values(const NodeView& v, int s0, int s1, int step) {
  const size_t n = v.seats.size();
  CHECK(v.matchups.size() == n * gs::kNumCombos && v.equity.size() == n * gs::kNumCombos);
  CHECK(v.seat_equity.size() == n);
  if (v.matchups.size() != n * gs::kNumCombos || v.equity.size() != n * gs::kNumCombos) return;
  const std::vector<gs::Card> board = board_of(v);
  const gs::CardMask bm = gs::mask_of(board);
  int checked = 0;
  for (int k = 0; k < 2; ++k) {
    const int s = k ? s1 : s0, o = k ? s0 : s1;
    const float* opp = v.reach.data() + size_t(o) * gs::kNumCombos;
    for (int c = 0; c < gs::kNumCombos; ++c) {
      const size_t i = size_t(s) * gs::kNumCombos + size_t(c);
      CHECK(v.equity[i] >= 0.f && v.equity[i] <= 1.f);
      if (gs::combo_mask(c) & bm) {
        CHECK(v.matchups[i] == 0.f && v.equity[i] == 0.f);
        continue;
      }
      if (!v.present[i] || (c % step) != 0) continue;
      double m = 0;  // the opponent's reach disjoint from the combo and the board
      for (int d = 0; d < gs::kNumCombos; ++d)
        if (!(gs::combo_mask(d) & (gs::combo_mask(c) | bm))) m += opp[d];
      CHECK_NEAR(v.matchups[i], m, 1e-3 * std::max(1.0, m));
      CHECK_NEAR(v.equity[i], brute_equity(board, opp, c), 2e-5);
      ++checked;
    }
  }
  CHECK(checked > 0);
  // Matchup weights describe one joint distribution of hand pairs: the two seats' equities sum to 1.
  CHECK_NEAR(v.seat_equity[size_t(s0)] + v.seat_equity[size_t(s1)], 1.0, 1e-4);
  for (size_t s = 0; s < n; ++s) {
    if (int(s) == s0 || int(s) == s1) continue;
    CHECK(v.seat_equity[s] == 0);
    for (int c = 0; c < gs::kNumCombos; ++c)
      CHECK(v.matchups[s * gs::kNumCombos + size_t(c)] == 0.f && v.equity[s * gs::kNumCombos + size_t(c)] == 0.f);
  }
  // Categories on the node's board, as classify_board.
  const Categories cat = classify_board(v.header.board);
  CHECK(cat.status.ok() && v.made_category == cat.made && v.draw_flags == cat.draws);
  // At a decision: the card-removal weighted frequencies sum to 1.
  if (v.header.kind == NodeKind::kDecision) {
    double sum = 0;
    for (double f : v.action_freq_real) sum += f;
    CHECK(v.action_freq_real.size() == v.header.actions.size());
    CHECK_NEAR(sum, 1.0, 1e-5);  // f32 strategies
  }
}

}  // namespace

TEST(ua1_blueprint_flags_and_live_values) {
  Status cs;
  JobRef job(job_create("nlhe_mccfr", cs));
  CHECK(run(*job.p, kOpts, 2).state == JobState::kFinished);
  SolRef live(job->solution());
  const Capabilities caps = live->capabilities();
  CHECK(caps.runouts && caps.card_abstraction && caps.node_locking && !caps.tree_editing);

  // A preflop decision: no flags but locks (MC18), no live seats, no categories.
  const NavResult root = nav(*live.p, "-", kAll);
  CHECK(root.status.ok() && root.node.header.street == Street::kPreflop);
  const NodeFlags& rf = root.node.flags;
  CHECK(!rf.abstracted && !rf.runouts && rf.locks && !rf.tree_edit && !rf.postflop_available);
  CHECK(rf.postflop == PostflopState::kNone && rf.postflop_reason.empty());
  CHECK(root.node.live_seats.empty() && root.node.matchups.empty() && root.node.made_category.empty());

  // The flop root of the limped pot: postflop goes on; the flop is offered.
  const NavResult fr = nav(*live.p, "C/X", kReach);
  CHECK(fr.status.ok() && fr.node.header.kind == NodeKind::kChance && fr.node.header.street == Street::kPreflop);
  CHECK(fr.node.live_seats == (I32Vec{0, 1}));
  CHECK(fr.node.flags.postflop == PostflopState::kAvailable && fr.node.flags.postflop_available);
  CHECK(fr.node.flags.postflop_reason.empty() && !fr.node.flags.runouts && !fr.node.flags.abstracted);
  const ChanceView ch = live->chance("C/X");
  CHECK(ch.status.ok() && ch.cards_per_deal == 3 && ch.street == Street::kFlop && ch.cards.size() == 52);
  CHECK(ch.postflop == PostflopState::kAvailable && ch.postflop_reason.empty());
  for (const CardOutcome& o : ch.cards) CHECK(o.state == CardState::kDealt && o.representative == o.card);

  // A flop decision: abstracted, runouts, the two live seats; matchups, equity and categories against brute force.
  using Clock = std::chrono::steady_clock;
  const auto ms = [](Clock::time_point a) { return std::chrono::duration<double, std::milli>(Clock::now() - a).count(); };
  auto t0 = Clock::now();
  const NavResult f = nav(*live.p, kFlop, kAll);
  const double first_ms = ms(t0);
  CHECK(f.status.ok() && f.node.header.street == Street::kFlop);
  const NodeFlags& ff = f.node.flags;
  CHECK(ff.abstracted && ff.runouts && !ff.locks && !ff.tree_edit && ff.postflop == PostflopState::kNone);
  CHECK(f.node.live_seats == (I32Vec{0, 1}));
  check_live_values(f.node, 0, 1, 211);
  CHECK(!f.node.values_stale && f.node.eqr.size() == 2 * size_t(gs::kNumCombos) && f.node.seat_eqr.size() == 2);
  CHECK(live_seat_view(f.node).seats.size() == 2);  // heads-up already: unchanged
  // The equity is cached per node: a second query answers the same rows.
  t0 = Clock::now();
  CHECK(nav(*live.p, kFlop, kReach | kEquity).node.equity == f.node.equity);
  const double cached_ms = ms(t0);
  // Turn and river nodes (more combos checked: the brute force is cheap there).
  const NavResult t = nav(*live.p, kFlop + "/X/X/D3c", kAll);
  CHECK(t.status.ok() && t.node.flags.abstracted && t.node.flags.runouts);
  check_live_values(t.node, 0, 1, 37);
  const NavResult rv = nav(*live.p, kFlop + "/X/X/D3c/X/X/D4d", kAll);
  CHECK(rv.status.ok() && rv.node.header.street == Street::kRiver);
  check_live_values(rv.node, 0, 1, 7);
  // Without kMatchups / kEquity / kCategories nothing of them is sent.
  const NavResult plain = nav(*live.p, kFlop, kStrategy | kReach);
  CHECK(plain.node.matchups.empty() && plain.node.equity.empty() && plain.node.made_category.empty());
  CHECK(plain.node.action_freq_real.size() == plain.node.header.actions.size());

  // Runouts: a turn template is served (one row per card); the flop deal is not a runout row.
  t0 = Clock::now();
  const RunoutReport rr = live->runouts(kFlop + "/X/X/D*", kStrategy | kEquity);
  std::printf("  flop node, all fields: %.1f ms (equity cached: %.1f ms); turn runout report: %.1f ms\n", first_ms,
              cached_ms, ms(t0));
  CHECK(rr.status.ok() && rr.rows.size() == 52 && rr.street == Street::kTurn && rr.seats.size() == 2);
  int avail = 0;
  double wsum = 0;
  for (const RunoutRow& row : rr.rows) {
    avail += row.available;
    wsum += row.weight;
  }
  CHECK(avail == 49);
  CHECK_NEAR(wsum, 1.0, 1e-9);
  const RunoutRow& r3c = rr.rows[size_t(*gs::parse_card("3c"))];
  const NavResult t3 = nav(*live.p, kFlop + "/X/X/D3c", kEquity);
  CHECK(r3c.available && r3c.seat_equity == t3.node.seat_equity);
  const RunoutReport rf_flop = live->runouts("C/X/D*", kStrategy);
  CHECK(rf_flop.status.code == Code::kUnsupported);
}

// A missing abstraction file: preflop browses, the flop root says why and offers no flop.
TEST(ua1_blueprint_abstraction_missing) {
  Status cs;
  JobRef job(job_create("nlhe_mccfr", cs));
  CHECK(run(*job.p, kOpts, 1).state == JobState::kFinished);
  const fs::path stdf = scratch("ua1_bp_std.gsol"), moved = scratch("ua1_bp_missing.gsol");
  CHECK(job->save(stdf.string(), SaveMode::kStandard).status.ok());
  // The same file with an abstraction nobody has: header rewritten, sections copied byte for byte.
  {
    const gs::solfile::FileInfo fi = gs::solfile::read_container(stdf.string(), [](const std::string&) { return true; });
    json h = json::parse(fi.header_text);
    h.erase("sections");
    h["abstraction"]["fingerprint"] = "sha256:" + std::string(64, 'e');
    h["abstraction"]["file_hint"] = "ua1_nowhere.gsabs";
    std::vector<gs::solfile::ContainerSection> secs;
    for (const gs::solfile::SectionRef& s : fi.sections)
      secs.push_back({s.name, s.codec, s.street, gs::solfile::read_section(fi, s), s.required});
    std::ofstream o(moved, std::ios::binary);
    o << gs::solfile::container_bytes(gs::solfile::json::parse(h.dump()), secs);
  }
  const SolutionProbe pr = probe_solution(moved.string());
  CHECK(pr.status.ok() && !pr.abstraction_available);
  Status os;
  SolRef opened(solution_open(moved.string(), kLoadDefault, os));
  if (!os.ok()) std::fprintf(stderr, "open: %s\n", os.message.c_str());
  CHECK(os.ok() && bool(opened));
  if (!opened) return;
  CHECK(nav(*opened.p, "-").status.ok());  // preflop browses
  {
    // MC19: and values, its flop roots paid at the spot's leaf model (the postflop strategy cannot be read).
    const NavResult rv = nav(*opened.p, "-", kStrategy | kReach | kValues | kActionValues);
    CHECK(rv.status.ok() && rv.node.values_iteration > 0 && rv.node.values_estimated);
    const size_t A = rv.node.header.actions.size();
    CHECK(rv.node.ev.size() == 2 * size_t(gs::kNumCombos) && rv.node.ev_se.size() == rv.node.ev.size());
    CHECK(rv.node.action_ev.size() == A * gs::kNumCombos && rv.node.action_ev_se.size() == rv.node.action_ev.size());
    int finite = 0;
    for (int c = 0; c < gs::kNumCombos; ++c)
      if (rv.node.present[size_t(c)]) finite += std::isfinite(rv.node.ev_se[size_t(c)]) && rv.node.ev_se[size_t(c)] >= 0.f;
    CHECK(finite > 1000);
  }
  const NavResult fr = nav(*opened.p, "C/X", kReach);
  CHECK(fr.status.ok() && fr.node.live_seats == (I32Vec{0, 1}));
  CHECK(fr.node.flags.postflop == PostflopState::kAbstractionMissing && !fr.node.flags.postflop_available);
  CHECK(fr.node.flags.postflop_reason == "abstraction missing");
  const ChanceView ch = opened->chance("C/X");
  CHECK(ch.status.code == Code::kUnsupported && ch.status.message == "abstraction missing");
  CHECK(ch.postflop == PostflopState::kAbstractionMissing && ch.cards.size() == 52);
  for (const CardOutcome& o : ch.cards) CHECK(o.state == CardState::kDead);
  CHECK(nav(*opened.p, kFlop).status.code == Code::kUnsupported);  // as before UA1
  // UA1 stage 2 ("Find abstraction file…"): OpenOptions::abstraction_file is tried instead of the hint. A file that
  // is not that abstraction (here: the solution itself) opens the solution as without one, with the reason.
  {
    OpenOptions oo;
    oo.load_mode = kLoadBrowseOnly;
    oo.abstraction_file = stdf.string();
    Status s2;
    SolRef again(solution_open(moved.string(), oo, s2));
    CHECK(s2.ok() && bool(again));
    if (again) {
      const NavResult r2 = nav(*again.p, "C/X", kReach);
      CHECK(r2.node.flags.postflop == PostflopState::kAbstractionMissing);
      const NavResult f2 = nav(*again.p, kFlop);
      CHECK(f2.status.code == Code::kUnsupported && f2.status.message.find(stdf.filename().string()) != std::string::npos);
    }
    oo.abstraction_file = (stdf.parent_path() / "ua1_no_such_file.gsabs").string();
    SolRef third(solution_open(moved.string(), oo, s2));
    CHECK(s2.ok() && bool(third));
    if (third) CHECK(nav(*third.p, "C/X", kReach).node.flags.postflop == PostflopState::kAbstractionMissing);
  }
  // A preflop-only save has no postflop at all.
  const fs::path pre = scratch("ua1_bp_pre.gsol");
  CHECK(job->save(pre.string(), SaveMode::kPreflopOnly).status.ok());
  SolRef po(solution_open(pre.string(), kLoadDefault, os));
  CHECK(os.ok() && bool(po));
  if (!po) return;
  CHECK(!po->capabilities().runouts);
  const NavResult pfr = nav(*po.p, "C/X", kReach);
  CHECK(pfr.node.flags.postflop == PostflopState::kNoPostflop && pfr.node.flags.postflop_reason == "this solution has no postflop");
  CHECK(po->chance("C/X").status.code == Code::kNotFound);
}

// Six seats: the BTN-vs-BB flop of a 6-max blueprint has live seats [BB, BTN]; the engine fills the live seats'
// matchups and equity only; live_seat_view gives the two-seat form runout reports use.
TEST(ua1_blueprint_six_seats) {
  const fs::path ex = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" / "6max_100bb_blueprint.ispot";
  json s = read_json(ex)["spot"];
  json& e = s["tree"]["postflop"][0]["tree"];  // one size per street keeps the 49 roots small
  for (const char* st : {"flop", "turn", "river"})
    for (json& r : e["sizes"][st]) {
      r["bet"] = std::string(st) == "flop" ? "50" : "75";
      r["raise"] = "3x";
    }
  e["raise_cap"] = {1, 1, 1};
  Status cs;
  JobRef job(job_create("nlhe_mccfr", cs));
  EngineOptions eo{"nlhe_mccfr", 2, Performance::kBalanced, kOpts + "}"};
  CHECK(job->build(s.dump(), eo).ok());
  const Progress ready = wait_for(*job.p, JobState::kReady);
  if (ready.state != JobState::kReady) std::fprintf(stderr, "build: %s\n", ready.error.message.c_str());
  CHECK(ready.state == JobState::kReady);
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 1;
  job->go(t);
  CHECK(wait_for(*job.p, JobState::kFinished).state == JobState::kFinished);
  SolRef live(job->solution());
  const std::string root = "F/F/F/R250/F/C", flop = root + "/DQsJh2h";  // BTN opens, BB calls
  const NavResult fr = nav(*live.p, root, kReach);
  CHECK(fr.status.ok() && fr.node.live_seats == (I32Vec{1, 5}));
  CHECK(fr.node.flags.postflop == PostflopState::kAvailable);
  const NavResult f = nav(*live.p, flop, kAll);
  CHECK(f.status.ok() && f.node.seats.size() == 6 && f.node.live_seats == (I32Vec{1, 5}));
  CHECK(f.node.header.actor == 1);  // BB acts first postflop
  check_live_values(f.node, 1, 5, 263);
  // The two-seat view: rows and entries of BB and BTN, the actor as a row, the seat ids kept.
  const NodeView v2 = live_seat_view(f.node);
  CHECK(v2.status.ok() && v2.seats.size() == 2);
  CHECK(v2.seats[0].id == "BB" && v2.seats[1].id == "BTN" && v2.seats[0].index == 1 && v2.seats[1].index == 5);
  CHECK(v2.live_seats == f.node.live_seats);
  CHECK(v2.header.actor == 0 && v2.header.stacks.size() == 2 && v2.header.committed.size() == 2);
  for (const Action& a : v2.header.actions) CHECK(a.seat == 0);
  CHECK(v2.reach.size() == 2 * size_t(gs::kNumCombos) && v2.equity.size() == 2 * size_t(gs::kNumCombos));
  for (int c = 0; c < gs::kNumCombos; c += 13) {
    CHECK(v2.reach[size_t(c)] == f.node.reach[size_t(gs::kNumCombos + c)]);
    CHECK(v2.reach[size_t(gs::kNumCombos + c)] == f.node.reach[size_t(5 * gs::kNumCombos + c)]);
    CHECK(v2.matchups[size_t(c)] == f.node.matchups[size_t(gs::kNumCombos + c)]);
  }
  CHECK(v2.seat_equity == (DoubleVec{f.node.seat_equity[1], f.node.seat_equity[5]}));
  CHECK(v2.strategy == f.node.strategy && v2.made_category == f.node.made_category);
  CHECK(live_seat_view(v2).seats.size() == 2);  // idempotent
  // Runout reports through the two-seat view: two seats, real weights.
  const RunoutReport rr = live->runouts(flop + "/X/X/D*", kStrategy);
  CHECK(rr.status.ok() && rr.seats.size() == 2);
  if (rr.status.ok()) {
    CHECK(rr.seats[0].id == "BB" && rr.seats[1].id == "BTN" && rr.average.seat_combos.size() == 2);
    double wsum = 0;
    for (const RunoutRow& row : rr.rows) wsum += row.weight;
    CHECK_NEAR(wsum, 1.0, 1e-9);
  }
}

// The equity helper on its own: a random opponent range (some combos 0) on flop, turn and river boards.
TEST(ua1_showdown_equity_brute_force) {
  uint64_t x = 0x9E3779B97F4A7C15ull;
  auto rnd = [&] {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return double(x >> 11) * (1.0 / 9007199254740992.0);
  };
  std::array<float, gs::kNumCombos> opp{};
  for (float& r : opp) r = rnd() < 0.3 ? 0.f : float(rnd());
  for (const char* b : {"QsJh2h", "QsJh2h3c", "QsJh2h3c4d", "AsKsQsJsTs"}) {
    const std::vector<gs::Card> board = *gs::parse_cards(b);
    std::array<float, gs::kNumCombos> eq{}, m{};
    gs::mccfr_engine::showdown_equity(board, opp, eq);
    gs::mccfr_engine::board_matchups(board, opp, m);
    const int step = board.size() == 3 ? 331 : 29;
    for (int c = 0; c < gs::kNumCombos; c += step) {
      if (gs::combo_mask(c) & gs::mask_of(board)) {
        CHECK(eq[size_t(c)] == 0.f && m[size_t(c)] == 0.f);
        continue;
      }
      CHECK_NEAR(eq[size_t(c)], brute_equity(board, opp.data(), c), 2e-5);
    }
  }
  // A royal flush on the board: every combo ties.
  const std::vector<gs::Card> royal = *gs::parse_cards("AsKsQsJsTs");
  std::array<float, gs::kNumCombos> eq{};
  gs::mccfr_engine::showdown_equity(royal, opp, eq);
  for (int c = 0; c < gs::kNumCombos; c += 101)
    if (!(gs::combo_mask(c) & gs::mask_of(royal))) CHECK_NEAR(eq[size_t(c)], 0.5, 1e-6);
  bool threw = false;
  try {
    gs::mccfr_engine::showdown_equity(*gs::parse_cards("QsQs2h"), opp, eq);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// UA1 timing (opt-in, docs/design/ua1.md §1.6): GPUSOLVER_UA1_BLUEPRINT names a saved blueprint (e.g. the 6-max
// one on the default abstraction); GPUSOLVER_UA1_FLOP its flop path (default: BTN opens, BB calls, QsJh2h). Prints
// the first and the cached all-fields query of the flop node and of a river node, and a turn runout report.
// Without the variable the test does nothing.
TEST(ua1_blueprint_query_times) {
  const char* file = std::getenv("GPUSOLVER_UA1_BLUEPRINT");
  if (!file || !*file) return;
  const char* fp = std::getenv("GPUSOLVER_UA1_FLOP");
  const std::string flop = fp && *fp ? fp : "F/F/F/R250/F/C/DQsJh2h";
  using Clock = std::chrono::steady_clock;
  const auto ms = [](Clock::time_point a) { return std::chrono::duration<double, std::milli>(Clock::now() - a).count(); };
  Status os;
  auto t0 = Clock::now();
  SolRef s(solution_open(file, kLoadDefault, os));
  std::printf("  open: %.0f ms (%s)\n", ms(t0), os.ok() ? "ok" : os.message.c_str());
  CHECK(os.ok() && bool(s));
  if (!s) return;
  for (const std::string& p : {flop, flop + "/X/X/D3c/X/X/D4d"}) {
    t0 = Clock::now();
    const NavResult a = nav(*s.p, p, kAll);
    const double first = ms(t0);
    t0 = Clock::now();
    const NavResult b = nav(*s.p, p, kAll);
    std::printf("  %s: %.1f ms, again %.1f ms (%s)\n", p.c_str(), first, ms(t0),
                a.status.ok() ? "ok" : a.status.message.c_str());
    CHECK(a.status.ok() && b.status.ok());
  }
  t0 = Clock::now();
  const RunoutReport rr = s->runouts(flop + "/X/X/D*", kStrategy | kEquity);
  std::printf("  runouts %s/X/X/D*: %.1f ms, %zu rows (%s)\n", flop.c_str(), ms(t0), rr.rows.size(),
              rr.status.ok() ? "ok" : rr.status.message.c_str());
  CHECK(rr.status.ok());
}
