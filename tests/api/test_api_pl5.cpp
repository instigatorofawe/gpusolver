// PL5 (docs/design/pl5.md): gs.sol/2 saves and browse-only opens of exact heads-up PLO solutions
// (hu_postflop_omaha): river / turn / flop round trips (G1, G2, G5), No rivers with river re-solves (G3, G4),
// writer determinism and Save As (G6), refusals (G7), robustness (G8), probe memory (G9), oversize records.

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>

#include "../test_framework.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gsol/gsol.hpp"
#include "gsol/omaha_sol.hpp"
#include "nlohmann/json.hpp"
#include "session/omaha_backend.hpp"
#include "session/omaha_resolve.hpp"
#include "spot/spot.hpp"

using json = nlohmann::json;
using namespace gs::api;
namespace fs = std::filesystem;

namespace {

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  ~Ref() {
    if (p) Release(p);
  }
  Ref(const Ref&) = delete;
  Ref& operator=(const Ref&) = delete;
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = Ref<Job, gs_api_job_release>;
using SolRef = Ref<Solution, gs_api_solution_release>;

struct ScopedTempDir {
  fs::path dir;
  explicit ScopedTempDir(const char* prefix) {
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = fs::temp_directory_path() /
          (std::string(prefix) + "_" + std::to_string(static_cast<long long>(getpid())) + "_" + std::to_string(ts));
    fs::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};
std::string tmp(const std::string& name) {
  static const ScopedTempDir d("gpusolver_pl5");
  return (d.dir / name).string();
}

json plo_spot(const char* street, const char* board, const char* r0, const char* r1, const char* bet = "50,pot",
              const char* raise = "pot", const char* variant = "plo4") {
  json s = json::parse(
      R"({"schema":"gs.spot/2","game":{"bb":2,"chip_unit":1},"start":{"pot":100},)"
      R"("seats":[{"id":"BB","stack":300},{"id":"BTN","stack":300}],)"
      R"("tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)"
      R"("raise_cap":[1,1,1],"cap_mode":"limit"}})");
  s["game"]["variant"] = variant;
  s["start"]["street"] = street;
  s["start"]["board"] = board;
  s["seats"][0]["range"] = r0;
  s["seats"][1]["range"] = r1;
  json sizes = json::object();
  const int first = std::string(street) == "flop" ? 0 : std::string(street) == "turn" ? 1 : 2;
  const char* names[] = {"flop", "turn", "river"};
  for (int st = first; st < 3; ++st)
    sizes[names[st]] = json::array({{{"seat", "BB"}, {"bet", bet}, {"raise", raise}},
                                    {{"seat", "BTN"}, {"bet", bet}, {"raise", raise}}});
  s["tree"]["sizes"] = sizes;
  return s;
}

json river_spot() { return plo_spot("river", "Th8h4s3c2h", "AA**,KK**,JT98,$ds:T9**", "AA**,KK**,AKQJ,9876"); }
json turn_spot() { return plo_spot("turn", "Jc8d5d2s", "AA**,KK**,QJT9", "AA**,QQ**,T987", "pot", ""); }
// turn_spot's board and tree with flop_spot's narrow ranges: every section of a turn file at about 24 KB (turn_spot's
// is about 900 KB), opened about 3x faster.
json narrow_turn_spot() { return plo_spot("turn", "Jc8d5d2s", "AAKK,QQJJ,T987", "AAQQ,KKJJ,9876", "pot", ""); }
json flop_spot() { return plo_spot("flop", "Jc8d5d", "AAKK,QQJJ,T987", "AAQQ,KKJJ,9876", "pot", ""); }

Progress wait_for(Job& j, std::initializer_list<JobState> states, double sec = 300) {
  Progress p;
  const auto t0 = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < sec) {
    p = j.progress(UINT64_MAX);
    for (JobState s : states)
      if (p.state == s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

EngineOptions omaha_opts(int threads) {
  EngineOptions o;
  o.engine_id = gs::spot::kOmahaEngineId;
  o.threads = threads;
  return o;
}

// Solves `spot` for `iterations` on a job (3 threads); false on failure.
bool solve(Job& job, const json& spot, uint32_t iterations) {
  if (!job.build(spot.dump(), omaha_opts(3)).ok()) return false;
  if (wait_for(job, {JobState::kReady, JobState::kFailed}).state != JobState::kReady) return false;
  Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  if (!job.go(t).ok()) return false;
  return wait_for(job, {JobState::kFinished, JobState::kFailed, JobState::kStopped}).state == JobState::kFinished;
}

// The same solve directly on the engine (bitwise the job's for every thread count, pl4.md P1): two threads, the
// job three.
struct Direct {
  gs::spot::HuSpot spot;
  std::unique_ptr<gs::ActionTree> tree;
  std::unique_ptr<gs::OmahaSolver> solver;
  Direct(const json& s, int iterations) {
    const gs::spot::CheckResult cr = gs::spot::check(s.dump());
    spot = *cr.hu;
    tree = std::make_unique<gs::ActionTree>(spot.tree);
    gs::OmahaSolverOptions o;
    o.num_threads = 2;
    solver = std::make_unique<gs::OmahaSolver>(*tree, spot.board, gs::spot::omaha_hand_sets(spot), spot.variant, o);
    solver->iterate(iterations);
  }
};

std::unique_ptr<gs::session::OmahaBackend> open_backend(const std::string& file, int threads = 0) {
  gs::session::OmahaBackend::OpenOptions o;
  o.threads = threads;
  Status st;
  auto b = gs::session::open_omaha_solution(file, st, o);
  if (!b) std::printf("  open %s: %s\n", file.c_str(), st.message.c_str());
  return std::unique_ptr<gs::session::OmahaBackend>(dynamic_cast<gs::session::OmahaBackend*>(b.release()));
}

// Largest |opened - live| over every stored decision instance (both average strategies, action-major).
double max_strategy_diff(const gs::OmahaSolver& opened, const gs::OmahaSolver& live, bool rivers = true) {
  double worst = 0;
  for (const gs::NodeRef at : live.decision_instances()) {
    if (!rivers && live.tree().node(at.node).street == gs::Street::kRiver) continue;
    const auto a = opened.average_strategy(at), b = live.average_strategy(at);
    if (a.size() != b.size()) return 1e9;
    for (size_t i = 0; i < a.size(); ++i) worst = std::max(worst, std::fabs(double(a[i]) - double(b[i])));
  }
  return worst;
}

json header_of(const std::string& file) {
  const SolutionProbe pr = probe_solution(file);
  return pr.status.ok() ? json::parse(pr.header_json) : json();
}

bool has_section(const json& h, const std::string& name) {
  for (const json& s : h["sections"])
    if (s["name"] == name) return true;
  return false;
}

std::string read_file(const std::string& f) {
  std::ifstream i(f, std::ios::binary);
  return {std::istreambuf_iterator<char>(i), std::istreambuf_iterator<char>()};
}
void write_file(const std::string& f, const std::string& b) {
  std::ofstream o(f, std::ios::binary | std::ios::trunc);
  o.write(b.data(), std::streamsize(b.size()));
}

constexpr double kQuantTol = 1.0 / 65535 + 1e-6;

// A dealt card below a chance path (the first one the chance view deals).
std::string first_card(Solution& sol, const std::string& path) {
  const ChanceView cv = sol.chance(path);
  for (const CardOutcome& co : cv.cards)
    if (co.state == CardState::kDealt) return gs::card_string(gs::Card(co.card));
  return {};
}

// The metrics of summary/root of a file (its header has none: read through the opened solution).
const Metric* metric(const MetricVec& m, const char* id) {
  for (const Metric& x : m)
    if (x.id == id) return &x;
  return nullptr;
}

// Round trip of one spot (G1 / G2 / G5): solve once, save each mode through the job, open through the API and the
// backend, compare.
void round_trip_mode(Job& job, const Direct& d, uint32_t iterations, SaveMode mode, const std::string& name);
void round_trip(const json& spot, uint32_t iterations, std::initializer_list<std::pair<SaveMode, const char*>> modes) {
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, spot, iterations));
  if (!job) return;
  const Direct d(spot, int(iterations));
  for (const auto& [mode, name] : modes) round_trip_mode(*job.p, d, iterations, mode, name);
}

void round_trip_mode(Job& job, const Direct& d, uint32_t iterations, SaveMode mode, const std::string& name) {
  Status st;
  const std::string file = tmp(name);
  const SaveResult sr = job.save(file, mode);
  CHECK(sr.status.ok());
  if (!sr.status.ok()) {
    std::printf("  save: %s\n", sr.status.message.c_str());
    return;
  }
  const bool rivers = mode == SaveMode::kStandard;

  // Header (pl5.md §2.1).
  const json h = header_of(file);
  CHECK(h["game"] == "hu_postflop_omaha" && h["schema"] == "gs.sol/2" && h["seats"] == 2);
  CHECK(h["save_mode"] == (rivers ? "standard" : "no_rivers"));
  CHECK(h["layout"]["hand_space"] == json::parse(R"({"cards":4,"count":270725,"order":"colex","variant":"plo4"})"));
  CHECK(h["provenance"]["engine"] == "hu_postflop_omaha");
  CHECK(has_section(h, "strategy/river") == rivers);

  // Every stored instance within one u16 step of the live strategies.
  auto b = open_backend(file);
  CHECK(bool(b));
  if (!b) return;
  const double diff = max_strategy_diff(b->solver(), *d.solver, rivers);
  std::printf("  %s: %llu bytes, max strategy diff %.3g (tol %.3g)\n", name.c_str(), (unsigned long long)sr.bytes,
              diff, kQuantTol);
  CHECK(diff <= kQuantTol);
  CHECK(b->solver().browse_only());

  // summary/root: the live solve's exploitability, MES and root EVs, bitwise.
  const MetricVec m = b->measure();
  const double ex = d.solver->exploitability_pct();
  const auto br = d.solver->best_response_values();
  const auto rv = d.solver->root_values();
  const double half = 50.0;
  CHECK(metric(m, "exploitability_pct") && metric(m, "exploitability_pct")->value == ex);
  CHECK(metric(m, "mes_seat0") && metric(m, "mes_seat0")->value == br[0] + half);
  CHECK(metric(m, "mes_seat1") && metric(m, "mes_seat1")->value == br[1] + half);
  CHECK(metric(m, "ev_seat0") && metric(m, "ev_seat0")->value == rv.game_value[0]);
  CHECK(metric(m, "ev_seat1") && metric(m, "ev_seat1")->value == rv.game_value[1]);
  CHECK_EQ(b->iteration(), iterations);

  // Through the API: root frequencies as the live solution's, the root EVs, a child and the line.
  SolRef live(job.solution());
  SolRef sol(solution_open(file, kLoadDefault, st));
  CHECK(bool(sol) && bool(live));
  if (!sol || !live) return;
  const Capabilities caps = sol->capabilities();
  CHECK(caps.variants == StringVec{"plo4"} && !caps.resumable && caps.runouts);  // PL7e: runouts for exact PLO
  NodeQuery q;
  q.path = "-";
  q.fields = kStrategy | kValues;
  const NodeView vo = sol->node(q), vl = live->node(q);
  CHECK(vo.status.ok() && vl.status.ok());
  CHECK_EQ(vo.action_freq.size(), vl.action_freq.size());
  for (size_t a = 0; a < vo.action_freq.size() && a < vl.action_freq.size(); ++a)
    CHECK(std::fabs(vo.action_freq[a] - vl.action_freq[a]) <= 2e-5);
  CHECK(vo.seat_ev.size() == 2 && vo.seat_ev[0] == rv.game_value[0] && vo.seat_ev[1] == rv.game_value[1]);
  CHECK(vo.iteration == iterations);
  const std::string child = vo.header.actions.empty() ? std::string() : vo.header.actions[0].token;
  const NodeView c1 = sol->node({child, kStrategy});
  CHECK(c1.status.ok() && c1.header.actor == 1);
  const LineResult ln = sol->line(child);
  CHECK(ln.status.ok() && ln.nodes.size() == 2);
  const TreeOutline out = sol->outline("-", 2);
  CHECK(out.status.ok() && !out.nodes.empty());
  // G9: the probe's memory covers the open.
  const SolutionProbe pr = probe_solution(file);
  CHECK(pr.status.ok() && pr.open_bytes == pr.browse_bytes && !pr.resumable);
  std::printf("  %s: open %llu bytes, probe %llu\n", name.c_str(), (unsigned long long)sol->memory_bytes(),
              (unsigned long long)pr.open_bytes);
  CHECK(pr.open_bytes >= sol->memory_bytes() && pr.open_bytes <= sol->memory_bytes() * 5 / 4 + (8u << 20));
}

// A small turn spot whose seat 1 holds one hand: a river card of that hand leaves seat 1 no hand (an unreachable
// subgame). Saved No rivers once (30 iterations).
json lone_turn_spot() { return plo_spot("turn", "Jc8d5d2s", "AAKK,T987,QQJT", "AsAhKsKh", "pot", ""); }
std::string lone_turn_file() {
  static const std::string f = [] {
    const std::string file = tmp("lone_nr.isol");
    Status st;
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(bool(job) && solve(*job.p, lone_turn_spot(), 30));
    CHECK(bool(job) && job->save(file, SaveMode::kNoRivers).status.ok());
    return file;
  }();
  return f;
}

double freq_sum(const NodeView& v) {
  double s = 0;
  for (double f : v.action_freq) s += f;
  return s;
}

// Brute-force joint reach mass: r0[i] x r1[j] over the hand pairs without a common card.
double brute_mass(const gs::OmahaSolver& s, const std::array<std::vector<float>, 2>& r) {
  double m = 0;
  const auto &m0 = s.hands(0).masks, &m1 = s.hands(1).masks;
  for (size_t i = 0; i < m0.size(); ++i) {
    if (r[0][i] == 0.f) continue;
    double row = 0;
    for (size_t j = 0; j < m1.size(); ++j)
      if (!(m0[i] & m1[j])) row += double(r[1][j]);
    m += double(r[0][i]) * row;
  }
  return m;
}

}  // namespace

// G1: river root, Standard.
TEST(api_pl5_river_round_trip) { round_trip(river_spot(), 60, {{SaveMode::kStandard, "river.isol"}}); }

// G2: turn root, Standard: the turn and all 48 river boards.
TEST(api_pl5_turn_round_trip) { round_trip(turn_spot(), 10, {{SaveMode::kStandard, "turn.isol"}}); }

// G5: flop root, Standard (small ranges), and No rivers (G3's file part), from one solve.
TEST(api_pl5_flop_round_trip) {
  round_trip(flop_spot(), 5, {{SaveMode::kStandard, "flop.isol"}, {SaveMode::kNoRivers, "flop_nr.isol"}});
}

// G3 / G4: a No rivers file re-solves a river subgame on demand: from the reach the opened flop and turn
// strategies give, on the template's re-rooted subtree, bitwise a direct OmahaSolver on those inputs, and the same
// for every thread count.
TEST(api_pl5_no_rivers_resolve) {
  const json spot = flop_spot();
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, spot, 20));
  const std::string file = tmp("resolve.isol");
  CHECK(job->save(file, SaveMode::kNoRivers).status.ok());
  SolRef sol(solution_open(file, kLoadDefault, st));
  CHECK(bool(sol));
  if (!sol) return;
  // A river line: check / check, a turn, check / check, a river.
  std::string path = "X/X";
  path += "/D" + first_card(*sol.p, path) + "/X/X";
  const std::string river_card = first_card(*sol.p, path);
  CHECK(!river_card.empty());
  path += "/D" + river_card;
  // Header and reach-only queries do not re-solve (outlines walk every line): the whole outline, and below the
  // river root without range fields until the subgame is solved.
  const uint64_t m0 = sol->memory_bytes();
  const TreeOutline whole = sol->outline("-", -1);
  CHECK(whole.status.ok() && whole.total_nodes > 0);
  const NodeView r0 = sol->node({path, kReach}), r1 = sol->node({path + "/X", kReach});
  CHECK(r0.status.ok() && r0.seat_combos.size() == 2 && r1.status.ok() && r1.seat_combos.empty());
  CHECK_EQ(sol->memory_bytes(), m0);
  const NodeView v = sol->node({path, kStrategy});
  CHECK(v.status.ok() && v.header.street == Street::kRiver && v.header.actor == 0);
  double sum = 0;
  for (double f : v.action_freq) sum += f;
  CHECK(std::fabs(sum - 1) <= 1e-6);
  // Deeper in the subgame (a bet), the line through it.
  const std::string deeper = path + "/" + v.header.actions.back().token;
  const NodeView v2 = sol->node({deeper, kStrategy});
  CHECK(v2.status.ok() && v2.header.actor == 1 && !v2.action_freq.empty());
  CHECK(sol->line(deeper).status.ok());
  CHECK(sol->memory_bytes() > m0);
  const NodeView r2 = sol->node({path + "/X", kReach});  // solved now: the range fields are there
  CHECK(r2.status.ok() && r2.seat_combos.size() == 2);

  auto b = open_backend(file, 1);
  auto b4 = open_backend(file, 4);
  CHECK(bool(b) && bool(b4));
  if (!b || !b4) return;
  const auto g = b->river_subgame(path);
  const auto g4 = b4->river_subgame(path);
  CHECK(g && g->solved() && g4 && g4->solved());
  if (!g || !g->solved() || !g4 || !g4->solved()) return;
  std::printf("  re-solve: %zu / %zu hands, %u iterations, %.4f%% of the river pot, %zu bytes cached\n",
              g->to_full[0].size(), g->to_full[1].size(), g->iterations, g->exploitability_pct, g->memory_bytes());
  CHECK(g->exploitability_pct <= 0.3 || g->iterations == 500);
  CHECK(g->iterations == g4->iterations && g->exploitability_pct == g4->exploitability_pct);
  // The cached subgame keeps strategies and ranges only (no training solver, workspaces or thread pool): the same
  // bytes for every thread count.
  CHECK_EQ(g->memory_bytes(), g4->memory_bytes());

  // The reach at the river root, walked independently over the opened strategies.
  const gs::OmahaSolver& os = b->solver();
  const gs::ActionTree& tree = b->tree();
  std::array<std::vector<float>, 2> reach{os.hands(0).weights, os.hands(1).weights};
  uint32_t node = 0;
  int board = 0;
  const std::string steps[] = {"X", "X", "", "X", "X", ""};
  std::vector<std::string> cards;
  {
    std::string s = path;
    for (size_t p = s.find("/D"); p != std::string::npos; p = s.find("/D", p + 1)) cards.push_back(s.substr(p + 2, 2));
  }
  int deal = 0;
  for (const std::string& step : steps) {
    const gs::TreeNode& n = tree.node(node);
    if (step.empty()) {  // a deal
      const gs::Card c = *gs::parse_card(cards[size_t(deal++)]);
      const gs::Street next = gs::Street(int(n.street) + 1);
      const auto [b0, b1] = os.child_boards(n.street, board);
      for (int cb = b0; cb < b1; ++cb) {
        const gs::BoardInstance& bi = os.board(next, cb);
        if (bi.cards[size_t(bi.num_cards - 1)] == c) board = cb;
      }
      for (int p = 0; p < 2; ++p)
        for (size_t h = 0; h < reach[size_t(p)].size(); ++h)
          if (os.hands(p).masks[h] & gs::card_bit(c)) reach[size_t(p)][h] = 0.f;
      node = tree.children(node)[0];
      continue;
    }
    const int p = n.player, nh = os.num_hands(p);
    const auto stg = os.average_strategy({node, board});
    for (int h = 0; h < nh; ++h) reach[size_t(p)][size_t(h)] *= stg[size_t(h)];  // action 0: check
    node = tree.children(node)[0];
  }
  CHECK(tree.node(node).street == gs::Street::kRiver);
  std::array<gs::HandSet, 2> sub_hands;
  for (int p = 0; p < 2; ++p) {
    std::vector<float> w;
    std::vector<int32_t> pos;
    for (size_t h = 0; h < reach[size_t(p)].size(); ++h)
      if (reach[size_t(p)][h] > 0.f) {
        w.push_back(reach[size_t(p)][h]);
        pos.push_back(int32_t(h));
      }
    CHECK(g->to_full[size_t(p)] == pos);
    const auto& gw = g->weights[size_t(p)];
    CHECK(gw.size() == w.size() && std::memcmp(gw.data(), w.data(), w.size() * sizeof(float)) == 0);
    gs::HandSet& hs = sub_hands[size_t(p)];
    const gs::HandSet& full = os.hands(p);
    hs.k = full.k;
    for (size_t j = 0; j < pos.size(); ++j) {
      const size_t h = size_t(pos[j]);
      hs.ids.push_back(full.ids[h]);
      hs.cards.push_back(full.cards[h]);
      hs.masks.push_back(full.masks[h]);
      hs.weights.push_back(w[j]);
    }
  }
  // The re-rooted subtree: as the tree a river spot with this pot and the stacks behind builds.
  {
    std::vector<int32_t> map;
    const gs::ActionTree sub = gs::session::river_subtree(tree, node, map);
    const int32_t pot = tree.pot(node), behind = 300 - tree.node(node).commit[0];
    json rs = plo_spot("river", "Jc8d5d2s2h", "AAKK", "AAQQ", "pot", "");
    rs["start"]["pot"] = pot;
    rs["seats"][0]["stack"] = behind;
    rs["seats"][1]["stack"] = behind;
    const gs::spot::CheckResult cr = gs::spot::check(rs.dump());
    CHECK(cr.hu.has_value());
    if (cr.hu) CHECK(gs::solfile::tree_section(sub) == gs::solfile::tree_section(gs::ActionTree(cr.hu->tree)));
  }
  // A direct solve of the extracted subgame: bitwise the re-solve, at every river decision.
  const gs::BoardInstance& rbi = os.board(gs::Street::kRiver, board);  // the instance resolve_river was given
  const std::vector<gs::Card> river_board(rbi.cards.begin(), rbi.cards.begin() + rbi.num_cards);
  gs::OmahaSolver direct(*g->tree, river_board, sub_hands, gs::Variant::kPlo4);
  int it = 0;
  while (it < int(g->iterations)) {
    direct.iterate(50);
    it += 50;
    if (direct.exploitability_pct() <= 0.3) break;
  }
  CHECK_EQ(uint32_t(it), g->iterations);
  for (const gs::NodeRef at : direct.decision_instances()) {
    const std::vector<float>&x = g->avg[at.node], &y = g4->avg[at.node];
    const auto a = direct.average_strategy(at);
    CHECK(a.size() == x.size() && std::memcmp(a.data(), x.data(), a.size() * sizeof(float)) == 0);
    CHECK(a.size() == y.size() && std::memcmp(a.data(), y.data(), a.size() * sizeof(float)) == 0);
  }
  // The node view reads the re-solve: the actor's frequencies over its reach.
  {
    const std::vector<float>& stg = g->avg[0];
    const gs::HandSet& hs = sub_hands[0];
    const int nh = hs.size();
    double tot = 0;
    for (float x : hs.weights) tot += x;
    for (size_t a = 0; a < v.action_freq.size(); ++a) {
      double c = 0;
      for (int h = 0; h < nh; ++h) c += double(hs.weights[size_t(h)]) * stg[a * size_t(nh) + size_t(h)];
      CHECK(std::fabs(v.action_freq[a] - c / tot) <= 1e-6);
    }
  }
  // The memory of the opened solution grows by the cached subgame.
  CHECK(b->memory_bytes() > b->solver().memory_bytes());
}

// G6: the writer is deterministic, Save As of an opened Standard file keeps its strategy sections byte for byte, and
// a No rivers Save As of it opens with the same flop and turn strategies.
TEST(api_pl5_writer_and_save_as) {
  const json spot = turn_spot();
  const Direct d(spot, 8);
  gs::solfile::OmahaSaveInput in;
  in.solver = d.solver.get();
  in.spot_json = gs::spot::check(spot.dump()).normalized_json;
  in.solution_id = "0190a3c2-0000-7000-8000-000000000000";
  in.summary_root_json = gs::solfile::omaha_summary_json({});
  const std::string a = gs::solfile::omaha_file_bytes(in), b = gs::solfile::omaha_file_bytes(in);
  CHECK(!a.empty() && a == b);

  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, spot, 8));
  const std::string f1 = tmp("sa_src.isol"), f2 = tmp("sa_copy.isol"), f3 = tmp("sa_nr.isol");
  CHECK(job->save(f1, SaveMode::kStandard).status.ok());
  SolRef sol(solution_open(f1, kLoadDefault, st));
  CHECK(bool(sol));
  if (!sol) return;
  const SaveResult r2 = sol->save(f2, SaveMode::kStandard);
  CHECK(r2.status.ok());
  const gs::solfile::FileInfo i1 = gs::solfile::read_omaha_info(f1), i2 = gs::solfile::read_omaha_info(f2);
  for (const char* name : {"tree", "hands", "boards", "strategy/turn", "strategy/river", "summary/root"}) {
    const auto* s1 = i1.find(name);
    const auto* s2 = i2.find(name);
    CHECK(s1 && s2);
    if (s1 && s2) CHECK(gs::solfile::read_section(i1, *s1) == gs::solfile::read_section(i2, *s2));
  }
  CHECK(json::parse(i2.header_text)["provenance"]["parent_solution_id"] == json::parse(i1.header_text)["solution_id"]);
  CHECK(sol->save(f3, SaveMode::kNoRivers).status.ok());
  auto bo = open_backend(f1);
  auto bn = open_backend(f3);
  CHECK(bool(bo) && bool(bn));
  if (bo && bn) CHECK(max_strategy_diff(bn->solver(), bo->solver(), false) == 0);
  // A No rivers file has no river strategies to save Standard.
  SolRef nr(solution_open(f3, kLoadDefault, st));
  CHECK(bool(nr));
  if (nr) {
    CHECK(!(nr->capabilities().save_modes & (1u << uint32_t(SaveMode::kStandard))));
    CHECK(nr->save(tmp("sa_bad.isol"), SaveMode::kStandard).status.code == Code::kUnsupported);
    CHECK(nr->save(tmp("sa_nr2.isol"), SaveMode::kNoRivers).status.ok());
  }
}

// G7: modes the format or the engine do not offer, and a record above the cap.
TEST(api_pl5_refusals) {
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, river_spot(), 10));
  const std::string f = tmp("refused.isol");
  SaveResult r = job->save(f, SaveMode::kFull);
  CHECK(r.status.code == Code::kUnsupported && r.status.message.find("Full saves") != std::string::npos);
  CHECK(job->save(f, SaveMode::kNoTurns).status.code == Code::kUnsupported);
  r = job->save(f, SaveMode::kNoRivers);
  CHECK(r.status.code == Code::kUnsupported && r.status.message.find("river root") != std::string::npos);
  CHECK(!fs::exists(f));
  const Direct d(river_spot(), 2);
  gs::solfile::OmahaSaveInput in;
  in.solver = d.solver.get();
  in.spot_json = gs::spot::check(river_spot().dump()).normalized_json;
  in.solution_id = "0190a3c2-0000-7000-8000-000000000001";
  in.summary_root_json = gs::solfile::omaha_summary_json({});
  in.max_record = 1000;
  r = gs::solfile::save_omaha(f, in);
  CHECK(r.status.code == Code::kUnsupported && r.status.message.find("per record") != std::string::npos);
  CHECK(!fs::exists(f));
}

// G8: damaged files give an error status (or a valid open), never a crash; named mismatches are kFormat; the
// hold'em reader refuses the game. A turn file of narrow ranges (every section kind; 216 damaged opens).
TEST(api_pl5_robustness) {
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, narrow_turn_spot(), 10));
  const std::string f = tmp("robust.isol");
  CHECK(job->save(f, SaveMode::kStandard).status.ok());
  const std::string good = read_file(f);
  try {
    (void)gs::solfile::read_info(f);
    CHECK(false);
  } catch (const gs::solfile::FormatError& e) {
    CHECK(std::string(e.what()).find("hu_postflop_omaha engine opens it") != std::string::npos);
  }
  const std::string bad = tmp("bad.isol");
  auto open_status = [&](const std::string& bytes) {
    write_file(bad, bytes);
    Status s;
    SolRef x(solution_open(bad, kLoadDefault, s));
    if (x) {
      NodeQuery q;
      q.path = "-";
      (void)x->node(q);
    }
    return s;
  };
  for (int i = 0; i < 16; ++i) {
    const Status s = open_status(good.substr(0, good.size() * size_t(i) / 16));
    CHECK(!s.ok());
  }
  std::mt19937 rng(5);
  int errors = 0;
  for (int i = 0; i < 200; ++i) {
    std::string b = good;
    b[rng() % b.size()] ^= char(1 + rng() % 255);
    errors += !open_status(b).ok();
  }
  std::printf("  200 byte flips: %d refused, the rest opened\n", errors);
  // A changed hand weight: the hands no longer match the stored spot's ranges.
  {
    const gs::solfile::FileInfo fi = gs::solfile::read_omaha_info(f);
    const auto* hs = fi.find("hands");
    std::string b = good;
    // Seat 0: u32 n, n ids, then the weights: flip the first weight's low byte.
    uint32_t n0;
    std::memcpy(&n0, b.data() + fi.data_start + hs->offset, 4);
    b[size_t(fi.data_start + hs->offset) + 4 + 4 * size_t(n0)] ^= 1;
    const Status s = open_status(b);
    CHECK(s.code == Code::kFormat && s.message.find("hands section") != std::string::npos);
  }
  // layout.hand_space naming another variant.
  {
    std::string b = good;
    const std::string from = R"("variant":"plo4"},"isomorphism")", to = R"("variant":"plo5"},"isomorphism")";
    const size_t p = b.find(from);
    CHECK(p != std::string::npos);
    if (p != std::string::npos) {
      b.replace(p, from.size(), to);
      const Status s = open_status(b);
      CHECK(s.code == Code::kFormat && s.message.find("hand_space") != std::string::npos);
    }
  }
  CHECK(open_status(good).ok());
}

// Oversize records (plo.md §6.1): a full-range PLO4 river record with 3 values per hand (4 actions) is above
// 1 MiB and forms its own chunk; it opens.
TEST(api_pl5_oversize_record) {
  const json spot = plo_spot("river", "Th8h4s3c2h", "****", "****", "33,66,pot", "");
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, spot, 1));
  const std::string f = tmp("oversize.isol");
  const SaveResult r = job->save(f, SaveMode::kStandard);
  CHECK(r.status.ok());
  const gs::solfile::FileInfo fi = gs::solfile::read_omaha_info(f);
  const auto* s = fi.find("strategy/river");
  CHECK(s != nullptr);
  if (!s) return;
  const std::string sec = gs::solfile::read_section(fi, *s);
  uint32_t nchunks = 0;
  std::memcpy(&nchunks, sec.data() + 8, 4);
  uint64_t biggest = 0;
  for (uint32_t c = 0; c < nchunks; ++c) {
    uint64_t raw = 0;
    std::memcpy(&raw, sec.data() + 16 + 32 * size_t(c) + 16, 8);
    biggest = std::max(biggest, raw);
  }
  std::printf("  full PLO4 river: %llu bytes, %u chunks, largest raw chunk %llu\n", (unsigned long long)r.bytes,
              nchunks, (unsigned long long)biggest);
  CHECK(biggest == 178365ull * 3 * 2);  // the 4-action root alone
  auto b = open_backend(f);
  CHECK(bool(b));
  // The estimate's raw save size (pl5.md §2.3): the strategy payload of the river's records.
  const Estimate est = estimate(spot.dump(), omaha_opts(1));
  CHECK(est.status.ok());
  const json det = json::parse(est.details_json);
  CHECK(det["save_bytes"]["standard"].get<uint64_t>() > biggest && !det["save_bytes"].contains("no_rivers"));
  // The hands section (raw, most of a full-range river file): exactly the estimate's save_bytes.hands.
  const auto* hs = fi.find("hands");
  CHECK(hs && hs->codec == "raw" && hs->length == det["save_bytes"]["hands"].get<uint64_t>());
  CHECK_EQ(det["save_bytes"]["hands"].get<uint64_t>(), 8ull + 8ull * 2 * 178365);
}

// A turn root saved No rivers (pl5.md §3.4): its rivers re-solve on X/X and bet/call lines; the cache keeps the last
// 4 subgames (an evicted river answers reach-only queries below its root without range fields until re-solved);
// a river that leaves a seat no hand is an unreachable subgame with uniform strategies.
TEST(api_pl5_resolve_turn_root_cache) {
  const std::string file = lone_turn_file();
  const json h = header_of(file);
  CHECK(h["save_mode"] == "no_rivers" && !has_section(h, "strategy/river") && has_section(h, "strategy/turn"));
  Status st;
  SolRef sol(solution_open(file, kLoadDefault, st));
  auto b = open_backend(file, 2);
  CHECK(bool(sol) && bool(b));
  if (!sol || !b) return;

  // (a) Rivers below check / check and bet / call.
  const NodeView root = sol->node({"-", kStrategy});
  CHECK(root.status.ok() && root.header.street == Street::kTurn && root.header.actions.size() == 2);
  if (root.header.actions.size() != 2) return;
  const std::string bet = root.header.actions.back().token;
  std::string call;
  for (const auto& a : sol->node({bet, kStrategy}).header.actions)
    if (a.kind == ActionKind::kCall) call = a.token;
  CHECK(!call.empty());
  for (const std::string& line : {std::string("X/X"), bet + "/" + call}) {
    const std::string path = line + "/D7c";
    const NodeView v = sol->node({path, kStrategy});
    CHECK(v.status.ok() && v.header.street == Street::kRiver && v.header.actor == 0);
    CHECK(std::fabs(freq_sum(v) - 1) <= 1e-6);
    const NodeView v2 = sol->node({path + "/" + v.header.actions.back().token, kStrategy});
    CHECK(v2.status.ok() && v2.header.actor == 1 && std::fabs(freq_sum(v2) - 1) <= 1e-6);
    const auto g = b->river_subgame(path);
    CHECK(g && g->solved() && g->to_full[1].size() == 1 && g->iterations > 0);
    if (g) CHECK(g->exploitability_pct <= 0.3 || g->iterations == 500);
    std::printf("  %s: %zu / %zu hands, %u iterations, %.4f%% of the river pot\n", path.c_str(),
                g ? g->to_full[0].size() : 0, g ? g->to_full[1].size() : 0, g ? g->iterations : 0,
                g ? g->exploitability_pct : 0.0);
  }

  // (b) Eviction: five rivers, the oldest drops out of the 4-entry cache.
  for (const char* c : {"2c", "3c", "4c", "6c", "7c"})
    CHECK(sol->node({std::string("X/X/D") + c, kStrategy}).status.ok());
  auto reach_fields = [&](const std::string& path) {
    const NodeView v = sol->node({path, kReach});
    CHECK(v.status.ok());
    return v.seat_combos.size();
  };
  CHECK_EQ(reach_fields("X/X/D2c/X"), size_t(0));  // evicted
  CHECK_EQ(reach_fields("X/X/D3c/X"), size_t(2));
  CHECK_EQ(reach_fields("X/X/D7c/X"), size_t(2));
  // The lookups above used 3c and 7c: the least recently used is now 4c.
  const uint64_t m4 = sol->memory_bytes();
  CHECK(sol->node({"X/X/D2c", kStrategy}).status.ok());  // re-solved: 4c drops out
  CHECK_EQ(reach_fields("X/X/D2c/X"), size_t(2));
  CHECK_EQ(reach_fields("X/X/D4c/X"), size_t(0));
  CHECK_EQ(reach_fields("X/X/D3c/X"), size_t(2));
  const uint64_t m4b = sol->memory_bytes();
  std::printf("  4 cached subgames: %llu / %llu bytes\n", (unsigned long long)m4, (unsigned long long)m4b);
  CHECK(m4b < m4 * 5 / 4 && m4 < m4b * 5 / 4);  // still four subgames of about the same size

  // (c) As takes seat 1's only hand: unreachable, uniform strategies, no range for seat 1.
  const NodeView u = sol->node({"X/X/DAs", kStrategy | kReach});
  CHECK(u.status.ok() && u.seat_combos.size() == 2 && u.seat_combos[0] > 0 && u.seat_combos[1] == 0);
  CHECK(!u.action_freq.empty());
  for (double f : u.action_freq) CHECK(std::fabs(f - 1.0 / double(u.action_freq.size())) <= 1e-6);
  CHECK(sol->node({"X/X/DAs/X", kStrategy}).status.ok());
  const auto g = b->river_subgame("X/X/DAs");
  CHECK(g && !g->solved() && g->to_full[0].empty() && g->to_full[1].empty());
  if (g) {  // X / X / deal: the river root (two actions: check, bet)
    const gs::ActionTree& t = b->tree();
    const uint32_t river_root = t.children(t.children(t.children(0)[0])[0])[0];
    CHECK(t.node(river_root).street == gs::Street::kRiver && t.node(river_root).num_children == 2);
    for (float x : g->strategy(t, river_root, b->solver().num_hands(0))) CHECK(x == 0.5f);
  }
}

// A river re-solve runs outside the cache's mutex: memory_bytes() answers during it, and a second query of the same
// river waits for that solve instead of starting another.
TEST(api_pl5_resolve_outside_lock) {
  const std::string file = lone_turn_file();
  const std::string path = "X/X/D7c";
  std::atomic<gs::session::OmahaBackend*> bp{nullptr};
  std::atomic<int> batches{0};
  bool mem_answered = false;
  std::future<std::shared_ptr<const gs::session::RiverSubgame>> second;
  gs::session::OmahaBackend::OpenOptions o;
  o.threads = 2;
  o.resolve.on_batch = [&](uint32_t) {
    if (batches++ > 0) return;
    gs::session::OmahaBackend* b = bp.load();
    auto mem = std::async(std::launch::async, [b] { return b->memory_bytes(); });
    mem_answered = mem.wait_for(std::chrono::seconds(30)) == std::future_status::ready;
    second = std::async(std::launch::async, [b, &path] { return b->river_subgame(path); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // lets the second query reach the in-flight solve
  };
  Status st;
  auto raw = gs::session::open_omaha_solution(file, st, o);
  auto* b = dynamic_cast<gs::session::OmahaBackend*>(raw.get());
  CHECK(b != nullptr);
  if (!b) return;
  bp = b;
  const auto g = b->river_subgame(path);
  CHECK(g && g->solved());
  CHECK(mem_answered);
  CHECK(second.valid());
  if (!g || !second.valid()) return;
  CHECK(second.get() == g);  // the same subgame: one solve
  CHECK_EQ(batches.load(), int((g->iterations + 49) / 50));
}

// line_freq (E9) of PLO lines, live and opened: M(state) / M(root) x the deal probabilities, M the joint mass of
// both seats' reach over hand pairs without a common card (OmahaSolver::joint_reach_mass against brute force).
TEST(api_pl5_line_freq) {
  {  // joint_reach_mass against brute force on random reaches (zeros included).
    const Direct d(flop_spot(), 0);
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> u(0.f, 1.f);
    std::array<std::vector<float>, 2> r{d.solver->hands(0).weights, d.solver->hands(1).weights};
    CHECK(std::fabs(d.solver->joint_reach_mass(r[0], r[1]) / d.solver->num_combinations() - 1) <= 1e-12);
    for (int p = 0; p < 2; ++p)
      for (float& x : r[size_t(p)]) x = u(rng) < 0.3f ? 0.f : u(rng);
    const double a = d.solver->joint_reach_mass(r[0], r[1]), bf = brute_mass(*d.solver, r);
    CHECK(bf > 0 && std::fabs(a / bf - 1) <= 1e-12);
  }
  const json spot = plo_spot("turn", "Jc8d5d2s", "AAKK,T987,QQJT", "AAQQ,KKJJ,9876", "pot", "");
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && solve(*job.p, spot, 20));
  const std::string file = tmp("line_freq_nr.isol");
  CHECK(job->save(file, SaveMode::kNoRivers).status.ok());
  SolRef sol(solution_open(file, kLoadDefault, st));
  SolRef live(job->solution());
  auto b = open_backend(file);
  CHECK(bool(sol) && bool(live) && bool(b));
  if (!sol || !live || !b) return;

  // Into a river (re-solved), through a bet and a call.
  std::vector<std::string> toks, paths;
  std::string path;
  for (std::string step : {"bet", "call", "D7c", "X", "bet"}) {
    if (step == "bet" || step == "call") {
      const NodeView pv = sol->node({path.empty() ? "-" : path, kStrategy});
      CHECK(pv.status.ok() && !pv.header.actions.empty());
      for (const auto& a : pv.header.actions)
        if ((step == "bet" && (a.kind == ActionKind::kBet || a.kind == ActionKind::kAllIn)) ||
            (step == "call" && a.kind == ActionKind::kCall))
          step = a.token;
    }
    toks.push_back(step);
    path += (path.empty() ? "" : "/") + step;
    paths.push_back(path);
  }
  // Brute force over the opened strategies (the river's from the re-solve).
  const gs::OmahaSolver& os = b->solver();
  const gs::ActionTree& tree = b->tree();
  std::array<std::vector<float>, 2> reach{os.hands(0).weights, os.hands(1).weights};
  const double m_root = brute_mass(os, reach);
  std::vector<double> want{1.0};
  uint32_t node = 0;
  int board = 0;
  double chance = 1;
  std::shared_ptr<const gs::session::RiverSubgame> sub;
  for (size_t i = 0; i < paths.size(); ++i) {
    const std::string prev = i == 0 ? "-" : paths[i - 1];
    const gs::TreeNode& n = tree.node(node);
    const std::string& step = toks[i];
    if (n.kind == gs::NodeKind::kChance) {
      const gs::Card c = *gs::parse_card(step.substr(1));
      const auto [b0, b1] = os.child_boards(n.street, board);
      chance /= double(52 - os.board(n.street, board).num_cards - 8);
      for (int cb = b0; cb < b1; ++cb) {
        const gs::BoardInstance& bi = os.board(gs::Street::kRiver, cb);
        if (bi.cards[size_t(bi.num_cards - 1)] == c) board = cb;
      }
      for (int p = 0; p < 2; ++p)
        for (size_t h = 0; h < reach[size_t(p)].size(); ++h)
          if (os.hands(p).masks[h] & gs::card_bit(c)) reach[size_t(p)][h] = 0.f;
      node = tree.children(node)[0];
    } else {
      const NodeView pv = sol->node({prev, kStrategy});
      size_t a = 0;
      while (a < pv.header.actions.size() && pv.header.actions[a].token != step) ++a;
      CHECK(a < pv.header.actions.size());
      const int p = n.player, nh = os.num_hands(p);
      if (!os.stores(node) && !sub) sub = b->river_subgame(prev);
      const std::vector<float> stg = os.stores(node) ? os.average_strategy({node, board}) : sub->strategy(tree, node, nh);
      for (int h = 0; h < nh; ++h) reach[size_t(p)][size_t(h)] *= stg[a * size_t(nh) + size_t(h)];
      node = tree.children(node)[a];
    }
    want.push_back(brute_mass(os, reach) / m_root * chance);
  }
  CHECK(tree.node(node).street == gs::Street::kRiver && sub != nullptr);

  NodeQuery q;
  q.path = paths.back();
  q.fields = kStrategy | kLineFreq;
  const NavResult r = sol->navigate(q);
  CHECK(r.status.ok() && r.line.size() == want.size());
  for (size_t i = 0; i < r.line.size() && i < want.size(); ++i) {
    std::printf("  line_freq %-16s %.6f (brute force %.6f)\n", r.line[i].path.c_str(), r.line[i].line_freq, want[i]);
    CHECK(std::fabs(r.line[i].line_freq - want[i]) <= 1e-9 * std::max(1.0, want[i]));
  }
  CHECK(std::fabs(r.node.header.line_freq - want.back()) <= 1e-9);
  CHECK(want.back() > 0 && want.back() < want[2]);
  // node() with line_freq alone (no strategies asked) on a fresh open: re-solves the river it needs.
  SolRef fresh(solution_open(file, kLoadDefault, st));
  CHECK(bool(fresh));
  if (fresh) {
    const NodeView v = fresh->node({paths.back(), kLineFreq});
    CHECK(v.status.ok() && std::fabs(v.header.line_freq - want.back()) <= 1e-9);
  }
  // The live job (every street's strategies, unquantized): the same line within the save's quantization.
  const NavResult lr = live->navigate(q);
  CHECK(lr.status.ok() && lr.line.size() == want.size());
  CHECK(!lr.line.empty() && lr.line[0].line_freq == 1.0);
  for (size_t i = 0; i < 4 && i < lr.line.size(); ++i) CHECK(std::fabs(lr.line[i].line_freq - want[i]) <= 1e-3);
}

// Rake on a re-rooted river subtree (pl5.md §3.4): every terminal keeps its pot and both seats' payoffs, so the
// re-solve's payoffs and rake equal the full tree's.
TEST(api_pl5_raked_river_subtree) {
  json spot = flop_spot();
  spot["game"]["rake"] = {{"pct", 5}, {"cap", 3}};
  const gs::spot::CheckResult cr = gs::spot::check(spot.dump());
  CHECK(cr.hu.has_value());
  if (!cr.hu) return;
  const gs::ActionTree tree(cr.hu->tree);
  CHECK(tree.config().raked());
  int roots = 0, terminals = 0;
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const gs::TreeNode& n = tree.node(i);
    if (n.street != gs::Street::kRiver || n.kind != gs::NodeKind::kDecision || n.parent < 0 ||
        tree.node(uint32_t(n.parent)).kind != gs::NodeKind::kChance)
      continue;
    ++roots;
    std::vector<int32_t> map;
    const gs::ActionTree sub = gs::session::river_subtree(tree, i, map);
    CHECK(sub.config().raked() && sub.config().initial_street == gs::Street::kRiver);
    for (uint32_t t = 0; t < tree.size(); ++t) {
      if (map[t] < 0 || !tree.is_terminal(t)) continue;
      ++terminals;
      const uint32_t s = uint32_t(map[t]);
      CHECK(sub.is_terminal(s) && sub.pot(s) == tree.pot(t));
      CHECK(sub.config().rake_of(sub.pot(s)) == tree.config().rake_of(tree.pot(t)));
      for (int p = 0; p < 2; ++p) CHECK(sub.payoff(s, p) == tree.payoff(t, p));
    }
  }
  std::printf("  %d river roots, %d terminals\n", roots, terminals);
  CHECK(roots > 1 && terminals > 0);
}
