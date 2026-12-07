// E9: runout reports, line frequency and tree outlines (docs/design/gui_contracts.md §4.3-§4.4) on the HU
// engine (live cpu solves and opened .isol files) and on the W0 stub.
// - runouts() equals per-card node queries through the navigator: every available card's row is the
//   navigate() of its target (isomorphic cards included, which also equal their representative's row within
//   float tolerance); dead cards are flagged; weights sum to 1 and are the per-card deal probabilities;
// - the average row equals the chance node's seat EV and equity when the template ends at D* (fresh values);
//   target_freq is the matchup-weighted frequency of the action below the deal;
// - line_freq equals the product of the matchup-weighted action frequencies (action_freq_real) and the deal
//   probabilities (runout weights) along the path, on flop (S3-like), turn (S2-sized) and river (S1-sized)
//   trees, and the composition of tools/dump_fixtures/compose_v02.cpp (W1's oracle);
// - outline() equals spot_outline() and the composed walk; errors follow §4.3 / §4.4.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "../temp_dir.hpp"
#include "../test_data.hpp"
#include "../test_framework.hpp"
#include "compose_v02.hpp"
#include "gpusolver/api/engine.hpp"

using namespace gs::api;

namespace {

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  Ref(Ref&& o) noexcept : p(o.p) { o.p = nullptr; }
  Ref& operator=(Ref&& o) noexcept {
    std::swap(p, o.p);
    return *this;
  }
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  T& operator*() const { return *p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = Ref<Job, gs_api_job_release>;
using SolRef = Ref<Solution, gs_api_solution_release>;

// Flop QsJh2h (clubs and diamonds interchangeable: isomorphic turn cards), small ranges; S3-like tree.
const char* kFlop =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":80},{"id":"BTN","role":"IP","stack":80}],)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
    R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
    R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";

// S2-sized: a turn spot with the SRP ranges (about 1,000 combos per seat), two turn sizes, a raise and two
// river sizes. QsJh8h2h: clubs and diamonds interchangeable on the river.
std::string turn_spot() {
  return std::string(R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)") +
         R"("players":[{"id":"BB","role":"OOP","stack":180},{"id":"BTN","role":"IP","stack":180}],)" +
         R"("start":{"street":"turn","board":"QsJh8h2h","pot":60},)" + R"("ranges":{"BB":")" +
         gs::test::kSrpOopRange + R"(","BTN":")" + gs::test::kSrpIpRange + R"("},)" +
         R"("tree":{"kind":"sizes","sizes":{"turn":[{"seat":"BB","bet":"33,75","raise":"2.5x"},)" +
         R"({"seat":"BTN","bet":"33,75","raise":"2.5x"}],)" +
         R"("river":[{"seat":"BB","bet":"50,100","raise":""},{"seat":"BTN","bet":"50,100","raise":""}]}}})";
}

// S1-sized: a river spot with the SRP ranges.
std::string river_spot() {
  return std::string(R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)") +
         R"("players":[{"id":"BB","role":"OOP","stack":150},{"id":"BTN","role":"IP","stack":150}],)" +
         R"("start":{"street":"river","board":"QsJh8h2h5c","pot":60},)" + R"("ranges":{"BB":")" +
         gs::test::kSrpOopRange + R"(","BTN":")" + gs::test::kSrpIpRange + R"("},)" +
         R"("tree":{"kind":"sizes","sizes":{"river":[{"seat":"BB","bet":"50,100","raise":"2.5x"},)" +
         R"({"seat":"BTN","bet":"50,100","raise":"2.5x"}]}}})";
}

Progress wait_for(Job& j, JobState s, int seconds = 120) {
  Progress p;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (std::chrono::steady_clock::now() < end) {
    p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

// A finished cpu solve of `spot` (the finish runs a value pass, so values are fresh).
struct Solved {
  JobRef job;
  SolRef sol;
};
Solved solve(const std::string& spot, uint32_t iterations, const char* engine = "hu_postflop") {
  Solved s;
  Status st;
  s.job = JobRef(job_create(engine, st));
  if (!s.job) return s;
  EngineOptions o;
  o.threads = 2;
  o.engine_json = R"({"backend":"cpu","isomorphism":true})";
  if (!s.job->build(spot, o).ok() || wait_for(*s.job, JobState::kReady).state != JobState::kReady) return s;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  if (!s.job->go(t).ok() || wait_for(*s.job, JobState::kFinished).state != JobState::kFinished) return s;
  s.sol = SolRef(s.job->solution());
  return s;
}

constexpr uint32_t kRunoutFields = kStrategy | kValues | kEquity;

NavResult nav(Solution& sol, const std::string& path, uint32_t fields) {
  NodeQuery q;
  q.path = path;
  q.fields = fields;
  q.with_line = false;
  return sol.navigate(q);
}

bool near_vec(const DoubleVec& a, const DoubleVec& b, double tol) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (!(std::fabs(a[i] - b[i]) <= tol * std::max(1.0, std::fabs(b[i])))) return false;
  return true;
}

// Every row of `r` against a per-card navigate() of its target (gui.md v0.2 acceptance: "runouts panel equals
// per-card node queries"), and the report's own invariants. `symmetric`: isomorphic rows equal their
// representative's (the engine; the stub's synthetic numbers are not suit-symmetric). Returns the number of
// isomorphic rows.
int check_report(Solution& sol, const RunoutReport& r, const std::string& templ, uint32_t fields,
                 bool symmetric = true) {
  CHECK(r.status.ok());
  if (!r.status.ok()) {
    std::fprintf(stderr, "  %s: %s (%s)\n", templ.c_str(), r.status.message.c_str(), r.status.location.c_str());
    return 0;
  }
  CHECK(r.template_path == templ);
  CHECK_EQ(int(r.rows.size()), 52);
  const ChanceView cv = sol.chance(r.chance_path);
  CHECK(cv.status.ok());
  CHECK(r.street == cv.street);
  double wsum = 0, tf = 0;
  int iso = 0, available = 0;
  uint32_t qf = kReach | kStrategy | kValues | kActionValues | kEquity;
  for (int c = 0; c < 52; ++c) {
    const RunoutRow& row = r.rows[size_t(c)];
    CHECK_EQ(row.card, c);
    CHECK(row.state == cv.cards[size_t(c)].state);
    CHECK_EQ(row.representative, cv.cards[size_t(c)].representative);
    if (row.state == CardState::kDead) {
      CHECK(!row.available && row.path.empty() && row.action_freq.empty() && row.seat_ev.empty() &&
            row.seat_combos.empty() && row.weight == 0);
      continue;
    }
    ++available;
    CHECK(row.available);
    const NavResult n = nav(sol, row.path, qf);
    CHECK(n.status.ok());
    CHECK(n.node.header.path == row.path);
    const bool decision = n.node.header.kind == NodeKind::kDecision;
    CHECK(near_vec(row.seat_combos, n.node.seat_combos, 1e-12));
    CHECK(near_vec(row.action_freq, (fields & kStrategy) && decision ? n.node.action_freq : DoubleVec{}, 1e-12));
    CHECK(near_vec(row.seat_ev, fields & kValues ? n.node.seat_ev : DoubleVec{}, 1e-12));
    CHECK(near_vec(row.action_ev_avg, (fields & kValues) && decision ? n.node.action_ev_avg : DoubleVec{}, 1e-12));
    CHECK(near_vec(row.seat_equity, fields & kEquity ? n.node.seat_equity : DoubleVec{}, 1e-12));
    CHECK(row.weight > 0 && row.target_freq >= 0 && row.target_freq <= 1 + 1e-9);
    wsum += row.weight;
    tf += row.weight * row.target_freq;
    // An isomorphic card's row is its own per-card query (above). It equals the representative's only as far
    // as the reach at the chance node is suit-symmetric: the engine solves the earlier streets' strategies of
    // suit-swapped hands separately, so after N iterations they agree to float drift, not bitwise (v02_e9.md §3).
    if (row.state == CardState::kIsomorphic && symmetric) {
      ++iso;
      const RunoutRow& rep = r.rows[size_t(row.representative)];
      CHECK(rep.state == CardState::kDealt);
      CHECK_NEAR(row.weight, rep.weight, 5e-3 * rep.weight);
      CHECK_NEAR(row.target_freq, rep.target_freq, 5e-3);
      CHECK(near_vec(row.seat_combos, rep.seat_combos, 5e-3));
      CHECK(near_vec(row.action_freq, rep.action_freq, 5e-3));
      CHECK(near_vec(row.seat_ev, rep.seat_ev, 5e-3));
      CHECK(near_vec(row.seat_equity, rep.seat_equity, 5e-3));
      CHECK(near_vec(row.action_ev_avg, rep.action_ev_avg, 5e-3));
    }
    if (available == 1) {
      CHECK(r.target_kind == n.node.header.kind);
      CHECK_EQ(r.actor, n.node.header.actor);
      CHECK_EQ(int(r.actions.size()), decision ? int(n.node.header.actions.size()) : 0);
      CHECK_EQ(r.iteration, n.node.iteration);
      CHECK_EQ(r.values_iteration, n.node.values_iteration);
    }
  }
  CHECK_NEAR(wsum, 1.0, 1e-9);
  CHECK_EQ(r.average.card, -1);
  CHECK(r.average.available && r.average.path == templ && r.average.weight == 1);
  CHECK_NEAR(r.average.target_freq, tf, 1e-12);
  return iso;
}

const NodeHeader* find_action(const NodeHeader& h, const std::string& token, int* index = nullptr) {
  for (size_t a = 0; a < h.actions.size(); ++a)
    if (h.actions[a].token == token) {
      if (index) *index = int(a);
      return &h;
    }
  return nullptr;
}

// line_freq along `path` (navigate with kLineFreq) against the product of the matchup-weighted action
// frequencies and the deal probabilities (runout weights) along it, and against W1's composition.
void check_line_freq(Solution& sol, const std::string& path) {
  NodeQuery q;
  q.path = path;
  q.fields = kStrategy | kReach | kLineFreq;
  const NavResult r = sol.navigate(q);
  CHECK(r.status.ok());
  if (!r.status.ok()) {
    std::fprintf(stderr, "  %s: %s\n", path.c_str(), r.status.message.c_str());
    return;
  }
  CHECK_NEAR(r.line.front().line_freq, 1.0, 0);
  CHECK_NEAR(r.node.header.line_freq, r.line.back().line_freq, 0);
  double product = 1;
  for (size_t i = 0; i < r.line.size(); ++i) {
    const NodeHeader& h = r.line[i];
    CHECK(h.line_freq >= 0 && h.line_freq <= 1 + 1e-12);
    CHECK(std::fabs(h.line_freq - product) <= 1e-7 * std::max(product, 1e-12));
    if (std::fabs(h.line_freq - product) > 1e-7 * std::max(product, 1e-12))
      std::fprintf(stderr, "  %s at %s: line_freq %.12g, product %.12g\n", path.c_str(), h.path.c_str(), h.line_freq,
                   product);
    if (i + 1 == r.line.size()) break;
    const std::string& next = r.line[i + 1].path;
    const std::string step = next.substr(h.path == "-" ? 0 : h.path.size() + 1);
    if (h.kind == NodeKind::kChance) {
      const RunoutReport rr = sol.runouts(h.path == "-" ? "D*" : h.path + "/D*", kStrategy);
      CHECK(rr.status.ok());
      int card = -1;
      for (const RunoutRow& row : rr.rows)
        if (row.available && row.path == next) card = row.card;
      CHECK(card >= 0);
      if (card >= 0) product *= rr.rows[size_t(card)].weight;
    } else {
      const NavResult n = nav(sol, h.path, kStrategy | kReach);
      int a = -1;
      find_action(n.node.header, step, &a);
      CHECK(a >= 0);
      if (a >= 0) product *= n.node.action_freq_real[size_t(a)];
    }
  }
  // W1's composition (one navigate per line node): the same arithmetic on the same reach.
  const NavResult c = compose::navigate_with_line_freq(sol, q);
  CHECK_EQ(c.line.size(), r.line.size());
  for (size_t i = 0; i < r.line.size() && i < c.line.size(); ++i)
    CHECK_NEAR(r.line[i].line_freq, c.line[i].line_freq, 1e-12 * std::max(1.0, c.line[i].line_freq));
  // Not asked, not computed.
  q.fields = kStrategy | kReach;
  const NavResult plain = sol.navigate(q);
  for (const NodeHeader& h : plain.line) CHECK(h.line_freq == -1.0);
  CHECK(plain.node.header.line_freq == -1.0);
  for (const NodeHeader& h : sol.line(path).nodes) CHECK(h.line_freq == -1.0);
  // node() fills its header too.
  q.fields = kReach | kLineFreq;
  CHECK_NEAR(sol.node(q).header.line_freq, r.node.header.line_freq, 0);
}

// The report against W1's composition (compose_v02.cpp): structure exactly, numbers within float tolerance.
// The composition asks kValues only, so on the HU engine it has no action_ev_avg (runouts() adds
// kActionValues for it, as §4.3 promises with kValues).
void check_against_composition(Solution& sol, const RunoutReport& r, const std::string& templ) {
  const RunoutReport c = compose::runouts(sol, templ, kRunoutFields);
  CHECK(c.status.ok());
  CHECK(r.chance_path == c.chance_path);
  CHECK_EQ(int(r.actions.size()), int(c.actions.size()));
  for (size_t i = 0; i < r.rows.size() && i < c.rows.size(); ++i) {
    const RunoutRow &a = r.rows[i], &b = c.rows[i];
    CHECK(a.available == b.available && a.state == b.state && a.path == b.path);
    CHECK_NEAR(a.weight, b.weight, 1e-12);
    CHECK_NEAR(a.target_freq, b.target_freq, 1e-12);
    CHECK(near_vec(a.action_freq, b.action_freq, 1e-12));
    CHECK(near_vec(a.seat_ev, b.seat_ev, 1e-12));
    CHECK(near_vec(a.seat_equity, b.seat_equity, 1e-12));
  }
  CHECK(near_vec(r.average.action_freq, c.average.action_freq, 1e-12));
  CHECK(near_vec(r.average.seat_ev, c.average.seat_ev, 1e-12));
  CHECK(near_vec(r.average.seat_equity, c.average.seat_equity, 1e-12));
}

std::string tmp_path(const std::string& name) {
  static const gs::test::ScopedTempDir d("gpusolver_e9");
  return d.file(name);
}

}  // namespace

// Flop runouts on the live engine: every turn after check-check and after bet-call, with a suffix, and every
// river after a fixed turn (dealt through an isomorphic card); per-card equality, isomorphic rows, the average
// row's identity with the chance node, and target_freq = action_freq_real below the deal.
TEST(api_e9_runouts_flop_live) {
  Solved s = solve(kFlop, 60);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  Solution& sol = *s.sol;
  CHECK(sol.capabilities().runouts);
  CHECK(nav(sol, "B20", kStrategy).status.ok());  // the flop bet token of this tree

  int iso = 0;
  for (const std::string t : {"X/X/D*", "X/X/D*/X", "B20/C/D*", "B20/C/D*/X/X", "X/X/D8d/X/X/D*", "X/X/D8c/X/X/D*"}) {
    const RunoutReport r = sol.runouts(t, kRunoutFields);
    iso += check_report(sol, r, t, kRunoutFields);
    check_against_composition(sol, r, t);
    const bool river = t.rfind("D8", std::string::npos) != std::string::npos;
    int available = 0;
    for (const RunoutRow& row : r.rows) available += row.available;
    CHECK_EQ(available, river ? 48 : 49);  // QsJh2h (+ the turn card) are dead
  }
  CHECK(iso > 0);  // clubs / diamonds

  // Template ending at the deal: the average row is the chance node's range values (fresh values: the
  // finish ran a value pass), seat EV and equity, by the identity sum_c weight_c x value_c = value at the chance
  // node (gui_contracts.md §4.3, v02_e9.md §2).
  for (const std::string chance : {"X/X", "B20/C"}) {
    const RunoutReport r = sol.runouts(chance + "/D*", kRunoutFields);
    const NavResult c = nav(sol, chance, kReach | kValues | kEquity);
    CHECK(c.status.ok() && r.status.ok());
    CHECK_EQ(int(c.node.seat_ev.size()), 2);
    CHECK_EQ(int(r.average.seat_ev.size()), 2);
    for (size_t p = 0; p < 2 && p < c.node.seat_ev.size() && p < r.average.seat_ev.size(); ++p) {
      CHECK_NEAR(r.average.seat_ev[p], c.node.seat_ev[p], 2e-3);
      CHECK_NEAR(r.average.seat_equity[p], c.node.seat_equity[p], 1e-5);
      if (std::fabs(r.average.seat_ev[p] - c.node.seat_ev[p]) > 2e-3)
        std::fprintf(stderr, "  %s seat %zu: average EV %.6f, chance node %.6f\n", chance.c_str(), p,
                     r.average.seat_ev[p], c.node.seat_ev[p]);
    }
    CHECK_NEAR(r.average.target_freq, 1.0, 1e-12);
  }

  // One action below the deal: target_freq is that action's matchup-weighted frequency at the dealt node.
  const RunoutReport r = sol.runouts("X/X/D*/X", kStrategy);
  for (const RunoutRow& row : r.rows) {
    if (!row.available) continue;
    const NavResult d = nav(sol, row.path.substr(0, row.path.size() - 2), kStrategy | kReach);
    int a = -1;
    find_action(d.node.header, "X", &a);
    CHECK(a >= 0);
    // Equal up to the float rounding of the child's reach (reach x strategy is stored as float).
    if (a >= 0) CHECK_NEAR(row.target_freq, d.node.action_freq_real[size_t(a)], 1e-6);
  }
  // Only kStrategy: no value vectors.
  CHECK(r.average.seat_ev.empty() && r.average.seat_equity.empty() && !r.average.action_freq.empty());
}

TEST(api_e9_runouts_errors_and_cancel) {
  Solved s = solve(kFlop, 10);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  Solution& sol = *s.sol;
  RunoutReport r = sol.runouts("X/X", kStrategy);  // no D*
  CHECK(r.status.code == Code::kInvalidArgument && r.status.location == "X/X" && r.rows.empty());
  r = sol.runouts("X/X/D*/X/X/D*", kStrategy);  // two
  CHECK(r.status.code == Code::kInvalidArgument);
  r = sol.runouts("X/B99/D*", kStrategy);  // a step that does not exist
  CHECK(r.status.code == Code::kNotFound && r.status.location == "B99");
  r = sol.runouts("X/D*", kStrategy);  // the chance path is a decision
  CHECK(r.status.code == Code::kInvalidArgument);
  r = sol.runouts("X/X/D*/B999", kStrategy);  // a step after D* that does not exist
  CHECK(r.status.code == Code::kNotFound && r.status.location == "B999" && r.rows.empty());
  CHECK(r.template_path == "X/X/D*/B999");
  // The two-argument form is epoch 0.
  CHECK(sol.runouts("X/X/D*", kStrategy).status.ok());
  RunoutQuery q;
  q.path_template = "X/X/D*";
  q.epoch = 5;
  sol.cancel_before(9);
  CHECK(sol.runouts(q).status.code == Code::kCancelled);
  q.epoch = 9;
  CHECK(sol.runouts(q).status.ok());
  q.epoch = 0;
  CHECK(sol.runouts(q).status.ok());
}

// S2-sized turn tree: river runouts (isomorphic rivers), per-card equality and line frequency.
TEST(api_e9_turn_s2_sized) {
  Solved s = solve(turn_spot(), 8);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  Solution& sol = *s.sol;
  const NavResult root = nav(sol, "-", kStrategy);
  CHECK(root.status.ok());
  std::string bet, raise;
  for (const Action& a : root.node.header.actions)
    if (a.kind == ActionKind::kBet && bet.empty()) bet = a.token;
  CHECK(!bet.empty());
  const auto t0 = std::chrono::steady_clock::now();
  int iso = check_report(sol, sol.runouts("X/X/D*", kRunoutFields), "X/X/D*", kRunoutFields);
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  iso += check_report(sol, sol.runouts(bet + "/C/D*/X", kRunoutFields), bet + "/C/D*/X", kRunoutFields);
  CHECK(iso > 0);
  std::fprintf(stderr, "  (S2-sized turn: runouts X/X/D* with per-card checks in %.0f ms)\n", ms);
  // The average row at the deal equals the chance node (identity of §4.3).
  const RunoutReport r = sol.runouts("X/X/D*", kRunoutFields);
  const NavResult c = nav(sol, "X/X", kReach | kValues | kEquity);
  for (size_t p = 0; p < 2 && p < c.node.seat_ev.size() && p < r.average.seat_ev.size(); ++p) {
    CHECK_NEAR(r.average.seat_ev[p], c.node.seat_ev[p], 5e-3);
    CHECK_NEAR(r.average.seat_equity[p], c.node.seat_equity[p], 1e-5);
  }
  check_line_freq(sol, "X/X/D9c/X");
  check_line_freq(sol, bet + "/C/D9d/X");
  check_line_freq(sol, "X/" + bet + "/C/D2c/X");
}

// S1-sized river tree: no chance node, so line_freq is the product of the action frequencies alone; a
// template there has no chance node to deal at.
TEST(api_e9_river_s1_sized) {
  Solved s = solve(river_spot(), 20);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  Solution& sol = *s.sol;
  const NavResult root = nav(sol, "-", kStrategy);
  std::vector<std::string> bets;
  for (const Action& a : root.node.header.actions)
    if (a.kind == ActionKind::kBet) bets.push_back(a.token);
  CHECK(bets.size() == 2);
  if (bets.size() < 2) return;
  check_line_freq(sol, "X/" + bets[1]);
  check_line_freq(sol, bets[0] + "/C");
  const NavResult raised = nav(sol, bets[0], kStrategy);
  for (const Action& a : raised.node.header.actions)
    if (a.kind == ActionKind::kRaise || a.kind == ActionKind::kAllIn) check_line_freq(sol, bets[0] + "/" + a.token);
  CHECK(sol.runouts("X/D*", kStrategy).status.code == Code::kInvalidArgument);  // X is not a chance node
}

TEST(api_e9_line_freq_flop) {
  Solved s = solve(kFlop, 30);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  check_line_freq(*s.sol, "X/X/D8d/X");    // through an isomorphic card on one of 8c / 8d
  check_line_freq(*s.sol, "X/X/D8c/X");
  check_line_freq(*s.sol, "B20/C/D3s/X/X/D4h/X");
  check_line_freq(*s.sol, "-");
}

// A saved Standard file answers the same way (per-card equality on the loaded solution; strategies are
// u16-quantized, so weights and frequencies equal the live solve's within the quantization step).
TEST(api_e9_opened_isol) {
  Solved s = solve(kFlop, 40);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  const std::string file = tmp_path("flop.isol");
  CHECK(s.job->save(file, SaveMode::kStandard).status.ok());
  Status st;
  SolRef loaded(solution_open(file, kLoadDefault, st));
  CHECK(st.ok() && bool(loaded));
  if (!loaded) return;
  CHECK(loaded->capabilities().runouts);
  for (const std::string t : {"X/X/D*", "B20/C/D*/X"}) {
    const RunoutReport a = loaded->runouts(t, kRunoutFields);
    check_report(*loaded, a, t, kRunoutFields);
    const RunoutReport b = s.sol->runouts(t, kStrategy);
    for (size_t i = 0; i < a.rows.size() && i < b.rows.size(); ++i) {
      CHECK(a.rows[i].available == b.rows[i].available && a.rows[i].path == b.rows[i].path);
      CHECK_NEAR(a.rows[i].weight, b.rows[i].weight, 1e-3 * std::max(1e-3, b.rows[i].weight));
      CHECK(near_vec(a.rows[i].action_freq, b.rows[i].action_freq, 1e-3));
    }
  }
  check_line_freq(*loaded, "B20/C/D8d/X");
  // Outline: the same template tree as the live solve.
  const TreeOutline lo = loaded->outline("-", -1), so = s.sol->outline("-", -1);
  CHECK(lo.status.ok() && so.status.ok());
  CHECK_EQ(lo.nodes.size(), so.nodes.size());
  for (size_t i = 0; i < lo.nodes.size() && i < so.nodes.size(); ++i) CHECK(lo.nodes[i].path == so.nodes[i].path);
  std::remove(file.c_str());
}

// The outline: the spot's template tree (spot_outline before Build, Solution::outline after), equal to the
// composed walk over navigate() / chance(); depth cuts, concrete starts, errors.
TEST(api_e9_outline) {
  const TreeOutline pre = spot_outline(kFlop, "-", -1);
  CHECK(pre.status.ok());
  CHECK(pre.from_path == "-" && !pre.truncated);
  CHECK_EQ(int64_t(pre.nodes.size()), pre.total_nodes);
  Solved s = solve(kFlop, 5);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  Solution& sol = *s.sol;
  const TreeOutline o = sol.outline("-", -1);
  const TreeOutline c = compose::outline(sol, "-", -1);
  CHECK(o.status.ok() && c.status.ok());
  CHECK_EQ(o.total_nodes, c.total_nodes);
  CHECK_EQ(o.nodes.size(), c.nodes.size());
  CHECK_EQ(o.nodes.size(), pre.nodes.size());
  for (size_t i = 0; i < o.nodes.size() && i < c.nodes.size() && i < pre.nodes.size(); ++i) {
    const OutlineNode &a = o.nodes[i], &b = c.nodes[i], &p = pre.nodes[i];
    CHECK(a.path == b.path && a.path == p.path);
    CHECK(a.kind == b.kind && a.actor == b.actor && a.pot == b.pot && a.street == b.street);
    CHECK(a.depth == b.depth && a.parent == b.parent && a.index_in_parent == b.index_in_parent);
    CHECK(a.child_count == b.child_count && a.stacks == b.stacks && a.committed == b.committed);
    CHECK_EQ(a.actions.size(), b.actions.size());
    for (size_t k = 0; k < a.actions.size() && k < b.actions.size(); ++k) {
      CHECK(a.actions[k].token == b.actions[k].token && a.actions[k].label == b.actions[k].label);
      CHECK(a.actions[k].pot_fraction == b.actions[k].pot_fraction && a.actions[k].bucket == b.actions[k].bucket);
    }
    CHECK(p.pot == a.pot && p.stacks == a.stacks && p.committed == a.committed && p.child_count == a.child_count);
  }
  // A concrete start reads its cards as D*; depth cuts keep child_count.
  const TreeOutline sub = sol.outline("X/X/D8d", 1), tsub = sol.outline("X/X/D*", 1);
  CHECK(sub.status.ok() && sub.from_path == "X/X/D*");
  CHECK_EQ(sub.nodes.size(), tsub.nodes.size());
  CHECK(!sub.nodes.empty() && sub.nodes[0].path == "X/X/D*" && sub.nodes[0].parent == -1);
  int cut = 0;
  for (const OutlineNode& n : sub.nodes) {
    CHECK(n.depth <= 1);
    if (n.depth == 1) cut += n.child_count > 0;
    if (n.depth == 1) CHECK(n.path.rfind("X/X/D*/", 0) == 0);
  }
  CHECK(cut > 0);
  CHECK_EQ(int(sub.nodes.size()), 1 + sub.nodes[0].child_count);
  const TreeOutline seat = sol.outline("BB:X/BTN:X/D*", 0);
  CHECK(seat.status.ok() && seat.from_path == "X/X/D*" && seat.nodes.size() == 1);
  // Errors.
  TreeOutline e = sol.outline("X/B99", 1);
  CHECK(e.status.code == Code::kNotFound && e.status.location == "B99" && e.from_path == "X/B99");
  e = sol.outline("X/D*", 1);
  CHECK(e.status.code == Code::kNotFound && e.status.location == "D*");
  e = sol.outline("X/X/D8s", 1);  // malformed? no: 8s is a card; Qs is on the board
  CHECK(e.status.ok());
  e = sol.outline("X/X/DQs", 1);
  CHECK(e.status.code == Code::kNotFound && e.status.location == "DQs");
  e = sol.outline("X/X/D8", 1);
  CHECK(e.status.code == Code::kInvalidArgument);
  e = spot_outline("{}", "-", -1);
  CHECK(e.status.code == Code::kInvalidArgument && !e.status.location.empty());
  std::string bad = kFlop;
  bad.replace(bad.find("\"stack\":80"), 10, "\"stack\":-5");
  e = spot_outline(bad, "-", -1);
  CHECK(e.status.code == Code::kInvalidArgument && e.status.location.rfind("/players", 0) == 0);
}

// A live Solution of an older build answers outline() with kStale, never with the new build's tree or a
// spot-parse error from the core's cleared spot text: whether its tree was never built (the review's race
// window: a rebuild accepted between the liveness check and the spot read) or already cached. Checked while
// the rebuild is in flight and after it is Ready on a different spot.
TEST(api_e9_outline_stale_rebuild) {
  Solved s = solve(kFlop, 2);
  CHECK(bool(s.sol));
  if (!s.sol) return;
  SolRef cached(s.job->solution());  // the same live Solution: its tree gets cached below
  CHECK(cached.p == s.sol.p);
  CHECK(cached->outline("-", 1).status.ok());
  // A second job whose Solution never had outline() asked: its tree is not cached when the rebuild lands.
  Solved u = solve(kFlop, 2);
  CHECK(bool(u.sol));
  if (!u.sol) return;
  EngineOptions o;
  o.threads = 2;
  o.engine_json = R"({"backend":"cpu","isomorphism":true})";
  const std::string other = river_spot();
  CHECK(u.job->build(other, o).ok());
  CHECK(s.job->build(other, o).ok());
  TreeOutline e = u.sol->outline("-", 1);  // building: the core's spot text may be empty or the old one
  CHECK(e.status.code == Code::kStale && e.nodes.empty());
  e = s.sol->outline("-", 1);
  CHECK(e.status.code == Code::kStale && e.nodes.empty());
  CHECK(wait_for(*u.job, JobState::kReady).state == JobState::kReady);
  CHECK(wait_for(*s.job, JobState::kReady).state == JobState::kReady);
  e = u.sol->outline("-", 1);  // Ready on the river spot: the old Solution still answers kStale
  CHECK(e.status.code == Code::kStale && e.nodes.empty());
  e = s.sol->outline("-", 1);
  CHECK(e.status.code == Code::kStale && e.nodes.empty());
  SolRef fresh(u.job->solution());
  CHECK(bool(fresh));
  if (!fresh) return;
  const TreeOutline r = fresh->outline("-", 0), pre = spot_outline(other, "-", 0);
  CHECK(r.status.ok() && pre.status.ok() && r.nodes.size() == 1 && pre.nodes.size() == 1);
  if (!r.nodes.empty() && !pre.nodes.empty()) CHECK(r.nodes[0].street == pre.nodes[0].street);
}

// A tree over kOutlineMaxNodes template nodes is cut at the cap (pre-order prefix, truncated set).
TEST(api_e9_outline_truncated) {
  const std::string spot =
      std::string(R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)") +
      R"("players":[{"id":"BB","role":"OOP","stack":400},{"id":"BTN","role":"IP","stack":400}],)" +
      R"("start":{"street":"flop","board":"QsJh2h","pot":20},"ranges":{"BB":"AA","BTN":"KK"},)" +
      R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"25,50,75,100","raise":"2x,3x,4x"},)" +
      R"({"seat":"BTN","bet":"25,50,75,100","raise":"2x,3x,4x"}],"turn":[{"seat":"BB","bet":"25,50,75,100","raise":"2x,3x,4x"},)" +
      R"({"seat":"BTN","bet":"25,50,75,100","raise":"2x,3x,4x"}],"river":[{"seat":"BB","bet":"25,50,75,100","raise":"2x,3x,4x"},)" +
      R"({"seat":"BTN","bet":"25,50,75,100","raise":"2x,3x,4x"}]}}})";
  const TreeOutline o = spot_outline(spot, "-", -1);
  if (o.status.code == Code::kInvalidArgument) {  // over check_spot's own limit: nothing to cut here
    std::fprintf(stderr, "  (tree over check_spot's limit: %s)\n", o.status.message.c_str());
    return;
  }
  CHECK(o.status.ok());
  std::fprintf(stderr, "  (outline cap: %lld template nodes)\n", static_cast<long long>(o.total_nodes));
  if (o.total_nodes <= kOutlineMaxNodes) {
    CHECK(!o.truncated && int64_t(o.nodes.size()) == o.total_nodes);
    return;
  }
  CHECK(o.truncated);
  CHECK_EQ(int(o.nodes.size()), kOutlineMaxNodes);
  const TreeOutline d2 = spot_outline(spot, "-", 2);
  CHECK(!d2.truncated);
  for (size_t i = 0; i < d2.nodes.size(); ++i) CHECK(d2.nodes[i].depth <= 2);
}

// The W0 stub (synthetic tree): the facade composes outlines and line_freq through the backend, and the
// answers equal W1's compositions exactly (the C7 seeds are dumped through them, byte for byte); a query
// while Running is served at a batch boundary.
TEST(api_e9_stub) {
  Status st;
  JobRef job(job_create("hu_postflop_stub", st));
  CHECK(bool(job));
  if (!job) return;
  job->build("", {});
  CHECK(wait_for(*job, JobState::kReady).state == JobState::kReady);
  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (!sol) return;
  CHECK(sol->capabilities().runouts);
  RunoutReport r = sol->runouts("X/B18/C/D*/X", kRunoutFields);
  check_report(*sol, r, "X/B18/C/D*/X", kRunoutFields, false);
  const RunoutReport c = compose::runouts(*sol, "X/B18/C/D*/X", kRunoutFields);
  for (size_t i = 0; i < r.rows.size() && i < c.rows.size(); ++i) {
    CHECK(r.rows[i].weight == c.rows[i].weight && r.rows[i].target_freq == c.rows[i].target_freq);
    CHECK(r.rows[i].action_freq == c.rows[i].action_freq && r.rows[i].seat_ev == c.rows[i].seat_ev);
    CHECK(r.rows[i].action_ev_avg == c.rows[i].action_ev_avg);
  }
  CHECK(r.average.seat_ev == c.average.seat_ev && r.average.action_freq == c.average.action_freq);
  NodeQuery q;
  q.path = "X/B18/C/D8d/X";
  q.fields = kStrategy | kReach | kLineFreq;
  const NavResult n = sol->navigate(q), cn = compose::navigate_with_line_freq(*sol, q);
  CHECK_EQ(n.line.size(), cn.line.size());
  for (size_t i = 0; i < n.line.size() && i < cn.line.size(); ++i) CHECK(n.line[i].line_freq == cn.line[i].line_freq);
  CHECK(n.node.header.line_freq == cn.node.header.line_freq && n.node.header.line_freq > 0);
  const TreeOutline o = sol->outline("-", 3), co = compose::outline(*sol, "-", 3);
  CHECK(o.status.ok() && o.nodes.size() == co.nodes.size() && o.total_nodes == co.total_nodes);
  // Running: one worker round trip at the next batch boundary.
  Targets t;
  t.target_metric = 0;
  t.max_iterations = 100000;
  CHECK(job->go(t).ok());
  CHECK(wait_for(*job, JobState::kRunning).state == JobState::kRunning);
  r = sol->runouts("X/B18/C/D*", kStrategy);
  CHECK(r.status.ok() && r.rows.size() == 52);
  job->stop();
  wait_for(*job, JobState::kStopped);
}
