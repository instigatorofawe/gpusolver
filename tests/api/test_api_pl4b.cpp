// PL4b (docs/design/pl4.md §11): the exact heads-up postflop PLO engine hu_postflop_omaha through the API:
// the spot layer's variant routing (B1), each engine's variant check (B2), estimate vs build (B3), the memory
// check before building (B4) and a solve end to end with navigation, range-level node fields and the refused
// save (B5).

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>

#include "../test_framework.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "nlohmann/json.hpp"
#include "spot/spot.hpp"

using json = nlohmann::json;
using namespace gs::api;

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

json plo_spot(const char* variant, const char* street, const char* board, const char* r0, const char* r1,
              const char* bet = "50,pot", const char* raise = "pot") {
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

json river_spot() {
  return plo_spot("plo4", "river", "Th8h4s3c2h", "AA**,KK**,JT98,$ds:T9**", "AA**,KK**,AKQJ,9876");
}

bool has_error_at(const DiagnosticVec& ds, const std::string& ptr) {
  for (const Diagnostic& d : ds)
    if (d.severity == 2 && d.pointer == ptr) return true;
  return false;
}

Progress wait_for(Job& j, std::initializer_list<JobState> states, double sec = 120) {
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

EngineOptions omaha_opts(int threads, const std::string& engine_json = "") {
  EngineOptions o;
  o.engine_id = gs::spot::kOmahaEngineId;
  o.threads = threads;
  o.engine_json = engine_json;
  return o;
}

const Metric* metric(const MetricVec& m, const char* id) {
  for (const Metric& x : m)
    if (x.id == id) return &x;
  return nullptr;
}

}  // namespace

// B1: check_spot routes on the variant; PLO spots normalize (variant, limit "pl", normalized range text) and
// key stably; hold'em spots keep their normal form; errors land at their pointers.
TEST(api_pl4b_spot_layer) {
  const json s = river_spot();
  const SpotCheck c = check_spot(s.dump());
  CHECK(c.status.ok());
  const json n = json::parse(c.normalized_json);
  CHECK(n["game"]["variant"] == "plo4");
  CHECK(n["game"]["limit"] == "pl");
  CHECK(n["seats"][0]["range"].is_string() && !n["seats"][0]["range"].get<std::string>().empty());
  CHECK(c.spot_key.rfind("3:", 0) == 0 && c.spot_key.size() == 34);
  const SpotCheck again = check_spot(c.normalized_json);  // the normal form is a fixed point
  CHECK(again.status.ok() && again.normalized_json == c.normalized_json && again.spot_key == c.spot_key);
  // Equivalent spellings (spaces, macro case) normalize alike (PloRangeExpr::normalized).
  json s2 = s;
  s2["seats"][0]["range"] = "AA** , KK**,JT98, $DS:T9**";
  const SpotCheck c2 = check_spot(s2.dump());
  CHECK(c2.status.ok() && c2.normalized_json == c.normalized_json && c2.spot_key == c.spot_key);
  // An explicit no-limit PLO spot keeps "nl"; plo5 and plo6 check.
  json nl = s;
  nl["game"]["limit"] = "nl";
  const SpotCheck cn = check_spot(nl.dump());
  CHECK(cn.status.ok() && json::parse(cn.normalized_json)["game"]["limit"] == "nl" &&
        cn.spot_key != c.spot_key);
  CHECK(check_spot(plo_spot("plo5", "turn", "Jc8d5d2s", "AA***", "KK***").dump()).status.ok());
  CHECK(check_spot(plo_spot("plo6", "flop", "Jc8d5d", "AA****", "******").dump()).status.ok());
  // Errors: a hold'em token in a PLO range, an unknown variant, a five-card pattern for PLO4.
  json bad = s;
  bad["seats"][1]["range"] = "AA**,AKs";
  const SpotCheck cb = check_spot(bad.dump());
  CHECK(!cb.status.ok() && has_error_at(cb.diagnostics, "/seats/1/range"));
  bad = s;
  bad["game"]["variant"] = "plo7";
  CHECK(has_error_at(check_spot(bad.dump()).diagnostics, "/game/variant"));
  bad = s;
  bad["seats"][0]["range"] = "AAKKQ";
  CHECK(has_error_at(check_spot(bad.dump()).diagnostics, "/seats/0/range"));
  // Hold'em: variant nlhe, no limit written for no-limit (keys unchanged by PL4b; the golden keys are tested
  // in test_spot.cpp).
  json h = s;
  h["game"]["variant"] = "nlhe";
  h["seats"][0]["range"] = "AA,KK";
  h["seats"][1]["range"] = "QQ,AKs";
  h["game"]["limit"] = "nl";
  const SpotCheck ch = check_spot(h.dump());
  CHECK(ch.status.ok());
  const json hn = json::parse(ch.normalized_json);
  CHECK(hn["game"]["variant"] == "nlhe" && !hn["game"].contains("limit"));
  // A PLO spot of three seats goes to the three-way path, which is hold'em only.
  json three = s;
  three["seats"].push_back({{"id", "CO"}, {"stack", 300}, {"range", "AA**"}});
  CHECK(!check_spot(three.dump()).status.ok());
}

// B2: each engine checks the variant; a range with no hand left on the board fails at its seat.
TEST(api_pl4b_engine_routing) {
  const std::string plo = river_spot().dump();
  EngineOptions hu;
  hu.engine_id = "hu_postflop";
  const Estimate e1 = estimate(plo, hu);
  CHECK(e1.status.code == Code::kInvalidArgument && e1.status.location == "/game/variant");
  json h = river_spot();
  h["game"]["variant"] = "nlhe";
  h["game"]["limit"] = "nl";
  h["seats"][0]["range"] = "AA,KK";
  h["seats"][1]["range"] = "QQ,AKs";
  const Estimate e2 = estimate(h.dump(), omaha_opts(1));
  CHECK(e2.status.code == Code::kInvalidArgument && e2.status.location == "/game/variant");
  // The builds fail the same way.
  Status st;
  {
    JobRef job(job_create("hu_postflop", st));
    CHECK(bool(job));
    CHECK(job->build(plo, hu).ok());
    const Progress p = wait_for(*job.p, {JobState::kReady, JobState::kFailed});
    CHECK(p.state == JobState::kFailed && p.error.message.find("/game/variant") != std::string::npos);
  }
  {
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(bool(job));
    CHECK(job->build(h.dump(), omaha_opts(1)).ok());
    const Progress p = wait_for(*job.p, {JobState::kReady, JobState::kFailed});
    CHECK(p.state == JobState::kFailed && p.error.message.find("/game/variant") != std::string::npos);
  }
  // Every hand of seat 0's range touches the board (the Th): an error at /seats/0/range, from estimate and
  // build.
  json dead = river_spot();
  dead["seats"][0]["range"] = "ThTd**";
  const Estimate e3 = estimate(dead.dump(), omaha_opts(1));
  CHECK(e3.status.code == Code::kInvalidArgument && e3.status.location == "/seats/0/range");
  // Unknown engine options are refused.
  const Estimate e4 = estimate(plo, omaha_opts(1, R"({"backend":"cpu"})"));
  CHECK(e4.status.code == Code::kInvalidArgument);
  // The registry lists the engine with its variants and limits; hold'em's engine lists nlhe.
  const EngineInfoVec es = engines();
  CHECK_EQ(es.size(), size_t(5));
  CHECK(es[0].caps.variants == StringVec{"nlhe"} && es[0].caps.limits == (StringVec{"nl", "pl"}));
  CHECK(es[3].id == gs::spot::kOmahaEngineId && es[3].primary_metric == "exploitability_pct");
  CHECK(es[3].caps.variants == (StringVec{"plo4", "plo5", "plo6"}) && es[3].caps.save_modes ==
                (1u << uint32_t(SaveMode::kStandard) | 1u << uint32_t(SaveMode::kNoRivers)));  // PL5
  CHECK(!es[3].caps.resumable && !es[3].caps.node_locking && !es[3].caps.isomorphism);
}

// B3: the estimate's solver bytes against the built engine's memory: equal on a full-range river (every
// subset bin occurs, so the bound is exact), an upper bound on narrowed ranges; streets and boards as the
// solver builds them.
TEST(api_pl4b_estimate_vs_build) {
  struct Case {
    json spot;
    int threads;
    bool exact;
  };
  const Case cases[] = {{plo_spot("plo4", "river", "Th8h4s3c2h", "****", "****", "pot", ""), 1, true},
                        {plo_spot("plo4", "river", "Th8h4s3c2h", "****", "****", "pot", ""), 3, true},
                        {plo_spot("plo4", "turn", "Jc8d5d2s", "AA**,KK**", "QQ**,JT98", "pot", ""), 4, false},
                        {plo_spot("plo4", "flop", "Jc8d5d", "AAKK,AAQQ", "KKQQ,JJT9", "pot", ""), 3, false}};
  for (const Case& c : cases) {
    const Estimate est = estimate(c.spot.dump(), omaha_opts(c.threads));
    CHECK(est.status.ok());
    if (!est.status.ok()) {
      std::printf("  estimate: %s at %s\n", est.status.message.c_str(), est.status.location.c_str());
      continue;
    }
    const json d = json::parse(est.details_json);
    const uint64_t inputs = d["memory"]["inputs"];
    const uint64_t solver_bytes = est.bytes - inputs;
    Status st;
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(job->build(c.spot.dump(), omaha_opts(c.threads)).ok());
    const Progress p = wait_for(*job.p, {JobState::kReady, JobState::kFailed});
    CHECK(p.state == JobState::kReady);
    std::printf("  %s %s, %d threads: estimate %llu (+ inputs %llu), built %llu bytes\n",
                c.spot["start"]["street"].get<std::string>().c_str(),
                c.spot["start"]["board"].get<std::string>().c_str(), c.threads,
                (unsigned long long)solver_bytes, (unsigned long long)inputs,
                (unsigned long long)p.memory_bytes);
    if (c.exact) CHECK_EQ(solver_bytes, p.memory_bytes);
    CHECK(solver_bytes >= p.memory_bytes);
    CHECK(est.bytes <= est.bytes_available);
    // Boards per street: every card (no isomorphism).
    const std::string street = c.spot["start"]["street"];
    const int64_t want_river = street == "river" ? 1 : street == "turn" ? 48 : 49 * 48;
    CHECK(!est.streets.empty() && est.streets.back().boards == want_river);
  }
}

// B4: the memory check before building, and the option that skips it.
TEST(api_pl4b_memory_check) {
  const std::string spot = river_spot().dump();
  Status st;
  {
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(job->build(spot, omaha_opts(1, R"({"_test_available_bytes":1000000})")).ok());
    const Progress p = wait_for(*job.p, {JobState::kReady, JobState::kFailed});
    CHECK(p.state == JobState::kFailed && p.error.code == Code::kOutOfMemory);
    CHECK(p.error.message.find("needs") != std::string::npos);
    CHECK_EQ(p.memory_bytes, uint64_t(0));  // nothing was allocated
  }
  {
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(job->build(spot, omaha_opts(1, R"({"_test_available_bytes":1000000,"memory_check":false})")).ok());
    const Progress p = wait_for(*job.p, {JobState::kReady, JobState::kFailed});
    CHECK(p.state == JobState::kReady);
  }
  const Estimate e = estimate(spot, omaha_opts(1, R"({"_test_available_bytes":1000000})"));
  CHECK(e.status.ok() && !e.fits_ram && !e.warnings.empty());
}

// B5: a solve end to end on a river and a turn spot: the reported exploitability is bitwise the engine's run
// directly on the same inputs, navigation works over the tree and boards, and the range-level fields match
// the strategies.
TEST(api_pl4b_solve_end_to_end) {
  const json spots[] = {river_spot(),
                        plo_spot("plo4", "turn", "Jc8d5d2s", "AA**,KK**,QJT9", "AA**,QQ**,T987", "pot", "")};
  for (const json& spot : spots) {
    Status st;
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(bool(job));
    CHECK(job->build(spot.dump(), omaha_opts(3)).ok());
    Progress p = wait_for(*job.p, {JobState::kReady, JobState::kFailed});
    CHECK(p.state == JobState::kReady);
    Targets t;
    t.target_metric = 0;
    t.max_iterations = 40;
    CHECK(job->go(t).ok());
    p = wait_for(*job.p, {JobState::kFinished, JobState::kFailed, JobState::kStopped});
    CHECK(p.state == JobState::kFinished);
    CHECK_EQ(p.iteration, 40u);
    const Metric* pct = metric(p.metrics, "exploitability_pct");
    CHECK(pct != nullptr);
    if (!pct) continue;

    // The same solve directly on the engine (one thread: bitwise the same, pl4.md §11.4).
    const gs::spot::CheckResult cr = gs::spot::check(spot.dump());
    const gs::spot::HuSpot& hs = *cr.hu;
    const gs::ActionTree tree(hs.tree);
    gs::OmahaSolverOptions o;
    o.num_threads = 1;
    gs::OmahaSolver direct(tree, hs.board, gs::spot::omaha_hand_sets(hs), hs.variant, o);
    direct.iterate(int(pct->at_iteration));
    const double want = direct.exploitability_pct();
    std::printf("  %s: %u iterations, exploitability %.6f%% pot (direct %.6f)\n",
                spot["start"]["street"].get<std::string>().c_str(), pct->at_iteration, pct->value, want);
    CHECK(std::bit_cast<uint64_t>(pct->value) == std::bit_cast<uint64_t>(want));
    direct.iterate(int(p.iteration - pct->at_iteration));

    SolRef sol(job->solution());
    CHECK(bool(sol));
    const Capabilities caps = sol->capabilities();
    CHECK(caps.variants == StringVec{"plo4"} && caps.runouts);  // PL7e: exact PLO serves runout reports
    // PL5: Standard, and No rivers below a turn root (pl5.md §2.2).
    CHECK(caps.save_modes == (spot["start"]["street"] == "river"
                                  ? 1u << uint32_t(SaveMode::kStandard)
                                  : (1u << uint32_t(SaveMode::kStandard) | 1u << uint32_t(SaveMode::kNoRivers))));
    // Root: both seats' combos, the actor's frequencies from the average strategy.
    NodeQuery q;
    q.path = "-";
    const NavResult nr = sol->navigate(q);
    CHECK(nr.status.ok());
    CHECK_EQ(nr.line.size(), size_t(1));
    const NodeView& v = nr.node;
    CHECK_EQ(v.seat_combos.size(), size_t(2));
    CHECK(v.present.empty() && v.strategy.empty());  // no per-hand arrays (PL6)
    CHECK_EQ(v.action_freq.size(), v.header.actions.size());
    double sum = 0;
    for (double f : v.action_freq) sum += f;
    CHECK(std::fabs(sum - 1) <= 1e-6);
    {
      const int nh = direct.num_hands(0);
      const std::vector<float> stg = direct.average_strategy({0, 0});
      for (size_t a = 0; a < v.action_freq.size(); ++a) {
        double c = 0, tot = 0;
        for (int i = 0; i < nh; ++i) {
          tot += direct.hands(0).weights[size_t(i)];
          c += double(direct.hands(0).weights[size_t(i)]) * stg[a * size_t(nh) + size_t(i)];
        }
        CHECK(std::fabs(v.action_freq[a] - c / tot) <= 1e-9);
      }
    }
    // Down the first action, and through a deal on the turn spot.
    std::string path = v.header.actions[0].token;  // OOP checks
    const NodeView v1 = sol->node({path, kStrategy | kReach});
    CHECK(v1.status.ok());
    CHECK(v1.header.actor == 1 && !v1.action_freq.empty());
    const LineResult ln = sol->line(path);
    CHECK(ln.status.ok() && ln.nodes.size() == 2 &&
          ln.nodes[0].action_freq.size() == v.header.actions.size());
    if (spot["start"]["street"] == "turn") {
      path += "/" + v1.header.actions[0].token;  // IP checks back: the river card
      const ChanceView cv = sol->chance(path);
      CHECK(cv.status.ok());
      int card = -1;
      for (const CardOutcome& co : cv.cards)
        if (co.state == CardState::kDealt) card = co.card;
      CHECK(card >= 0);
      path += "/D" + gs::card_string(gs::Card(card));
      const NodeView v2 = sol->node({path, kStrategy});
      CHECK(v2.status.ok());
      CHECK(v2.header.street == Street::kRiver && v2.header.actor == 0);
      double s2 = 0;
      for (double f : v2.action_freq) s2 += f;
      CHECK(std::fabs(s2 - 1) <= 1e-6);
      CHECK(v2.seat_combos[0] > 0 && v2.seat_combos[0] <= v.seat_combos[0]);
      const TreeOutline out = sol->outline("-", 2);
      CHECK(out.status.ok() && !out.nodes.empty());
    }
    // Values: a value pass gives the root's seat EVs (they sum to the pot, unraked).
    NodeQuery qv;
    qv.path = "-";
    qv.fields = kStrategy | kValues;
    qv.allow_stale_values = false;
    const NodeView vv = sol->node(qv);
    CHECK(vv.status.ok() && vv.seat_ev.size() == 2 && vv.values_iteration == p.iteration);
    if (vv.seat_ev.size() == 2) CHECK(std::fabs(vv.seat_ev[0] + vv.seat_ev[1] - 100.0) <= 1e-3);
    // Saving (PL5): Full is refused; a Standard save to a missing directory fails with an I/O error.
    CHECK(job->save("/nonexistent/x.isol", SaveMode::kFull).status.code == Code::kUnsupported);
    CHECK(job->save("/nonexistent/x.isol", SaveMode::kStandard).status.code == Code::kIo);
  }
}

// Review fixes (pl4.md §11.11): the API entry points that read hold'em spots or solutions refuse PLO at
// /game/variant or with kUnsupported, a PLO document's engine options are checked with the PLO engine's
// parser, and a thread-count raise after the build keeps to the memory check.
TEST(api_pl4b_review_fixes) {
  const std::string spot = river_spot().dump();
  // spot_outline needs the hold'em template tree: refused at /game/variant; describe_tree serves PLO spots.
  const TreeOutline so = spot_outline(spot, "-", 2);
  CHECK(so.status.code == Code::kInvalidArgument && so.status.location == "/game/variant");
  const TreeDescription td = describe_tree(spot);
  CHECK(td.status.ok() && td.total_nodes > 0);
  // The tree configuration text is hold'em only, also for a no-limit PLO spot.
  json nl = river_spot();
  nl["game"]["limit"] = "nl";
  const PioConfigText px = export_pio_config(nl.dump());
  CHECK(px.status.code == Code::kInvalidArgument && px.status.location == "/game/variant" && px.text.empty());
  // spot::compile is the hold'em engines' input.
  bool threw = false;
  try {
    gs::spot::compile(spot);
  } catch (const gs::spot::SpotError& e) {
    threw = e.pointer == "/game/variant";
  }
  CHECK(threw);
  // A gs.spotdoc/2 without engine_id: the options of the spot's engine (no warning for memory_check).
  auto doc = [&](const json& options, const char* engine_id) {
    json d = {{"schema", "gs.spotdoc/2"}, {"spot", river_spot()}, {"engine", {{"options", options}}}};
    if (engine_id) d["engine"]["engine_id"] = engine_id;
    return check_spot(d.dump());
  };
  auto warns_at_options = [](const SpotCheck& c) {
    for (const Diagnostic& d : c.diagnostics)
      if (d.severity == 1 && d.pointer == "/engine/options") return true;
    return false;
  };
  CHECK(!warns_at_options(doc({{"memory_check", false}}, nullptr)));
  CHECK(!warns_at_options(doc({{"memory_check", false}}, gs::spot::kOmahaEngineId)));
  CHECK(warns_at_options(doc({{"memory_check", "yes"}}, nullptr)));
  CHECK(warns_at_options(doc({{"memory_check", "yes"}}, gs::spot::kOmahaEngineId)));
  CHECK(warns_at_options(doc({{"memory_check", false}}, "hu_postflop")));  // the hold'em engine's parser
  // Bad engine options: the estimate's error at /engine/options.
  const Estimate be = estimate(spot, omaha_opts(1, R"({"memory_check":"yes"})"));
  CHECK(be.status.code == Code::kInvalidArgument && be.status.location == "/engine/options");

  // A hold'em pot-limit solution reports its own limit.
  {
    json hs = json::parse(
        R"({"schema":"gs.spot/2","game":{"variant":"nlhe","limit":"pl","bb":2,"chip_unit":1},)"
        R"("start":{"street":"river","board":"Th8h4s3c2d","pot":100},)"
        R"("seats":[{"id":"BB","stack":300,"range":"AA,KK,T9s"},{"id":"BTN","stack":300,"range":"AA,QQ,98s"}],)"
        R"("tree":{"kind":"sizes","syntax":"pio","raise_cap":[1,1,1],"cap_mode":"limit",)"
        R"("sizes":{"river":[{"seat":"BB","bet":"pot"},{"seat":"BTN","bet":"pot"}]}}})");
    Status st;
    JobRef job(job_create("hu_postflop", st));
    EngineOptions o;
    o.engine_id = "hu_postflop";
    o.threads = 1;
    o.engine_json = R"({"backend":"cpu"})";
    CHECK(job->build(hs.dump(), o).ok());
    const Progress p = wait_for(*job.p, {JobState::kReady, JobState::kFailed});
    CHECK(p.state == JobState::kReady);
    if (p.state != JobState::kReady) std::printf("  hold'em pl build: %s\n", p.error.message.c_str());
    SolRef sol(job->solution());
    CHECK(bool(sol) && sol->capabilities().limits == StringVec{"pl"} && sol->capabilities().runouts);
  }

  // runouts() on a PLO solution: PL4b answered kUnsupported (its node views have no 1,326-combo arrays); PL7e
  // serves it from range-level views and query_hands (pl7e.md §3): one row per card, the 48 rivers available.
  Status st;
  const json turn = plo_spot("plo4", "turn", "Jc8d5d2s", "AA**", "QQ**", "pot", "");
  {
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(job->build(turn.dump(), omaha_opts(2)).ok());
    Progress p = wait_for(*job.p, {JobState::kReady, JobState::kFailed});
    CHECK(p.state == JobState::kReady);
    SolRef sol(job->solution());
    CHECK(bool(sol));
    const RunoutReport rr = sol->runouts("X/X/D*", kStrategy);
    CHECK(rr.status.ok() && rr.rows.size() == 52u);
    int avail = 0;
    for (const RunoutRow& row : rr.rows) avail += row.available;
    CHECK_EQ(avail, 48);
    CHECK(sol->capabilities().limits == StringVec{"pl"});
  }

  // Raising the thread count after the build: with memory_check, only as many threads as the available memory
  // allows (here the build's own estimate); without it, all of them. A one-size river (few rows per traversal, so
  // the 1-thread build is small next to 15 more workers' rows; PL4k sizes each worker's lanes to its batches).
  const std::string raise_spot =
      plo_spot("plo4", "river", "Th8h4s3c2h", "AA**,KK**,QQ**,JJ**", "AA**,KK**,QQ**,99**", "", "").dump();
  const Estimate e1 = estimate(raise_spot, omaha_opts(1));
  CHECK(e1.status.ok());
  const gs::spot::CheckResult cr = gs::spot::check(raise_spot);
  const gs::ActionTree tree(cr.hu->tree);
  gs::OmahaSolverOptions so1;
  so1.num_threads = 1;
  const gs::OmahaSolver ref(tree, cr.hu->board, gs::spot::omaha_hand_sets(*cr.hu), cr.hu->variant, so1);
  const uint64_t now = ref.memory_bytes();
  int fit = 1;
  for (int t = 16; t > 1 && fit == 1; --t)
    if (ref.memory_at_threads(t).total() - now <= e1.bytes) fit = t;
  std::printf("  thread raise: build %llu bytes, available %llu, 16 threads need %llu more; %d fit\n",
              (unsigned long long)now, (unsigned long long)e1.bytes,
              (unsigned long long)(ref.memory_at_threads(16).total() - now), fit);
  CHECK(fit > 1 && fit < 16);  // the case exercises the clamp
  for (const bool check_on : {true, false}) {
    const std::string ej = "{\"_test_available_bytes\":" + std::to_string(e1.bytes) +
                           (check_on ? "}" : ",\"memory_check\":false}");
    JobRef job(job_create(gs::spot::kOmahaEngineId, st));
    CHECK(job->build(raise_spot, omaha_opts(1, ej)).ok());
    Progress p = wait_for(*job.p, {JobState::kReady, JobState::kFailed});
    CHECK(p.state == JobState::kReady && p.threads == 1);
    CHECK(job->set_performance(Performance::kBalanced, 16).ok());
    const auto t0 = std::chrono::steady_clock::now();
    while (p.threads == 1 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(30)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      p = job->progress(UINT64_MAX);
    }
    CHECK_EQ(p.threads, check_on ? fit : 16);
    if (check_on) {
      p = job->progress(0);
      bool warned = false;
      for (const std::string& l : p.log)
        warned = warned || l.find("threads instead of 16") != std::string::npos;
      CHECK(warned);
    }
  }
}
