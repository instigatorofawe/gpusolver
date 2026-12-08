// E7a: the production gs.sol writer and reader (gs.sol/2 since MC0b) (contract C9, docs/design/gsol_format.md).
// - the writer reproduces the W0 golden byte for byte from the same input; the reader opens the golden;
// - a turn spot with suit isomorphism round-trips (boards section, zstd chunks): every strategy within u16
//   quantization, root EVs within 1e-4 pot of the live solve, navigation equal on the live and loaded solutions;
// - save on the JobCore worker (Job::save path) -> solution_open through the facade -> browse;
// - tree fingerprint mismatch -> kFormat; truncated / corrupted files -> an error, never a crash;
// - canonical JSON vectors (schemas/README.md §3).
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>
#include <thread>

#include "../temp_dir.hpp"
#include "../test_framework.hpp"
#include "engine_test_backend.hpp"
#include "golden.hpp"
#include "turn_golden.hpp"
#include "gpusolver/api/engine.hpp"
#include "gsol/gsol.hpp"
#include "gsol/hu_solution.hpp"
#include "gsol/json.hpp"
#include "mini_json.hpp"
#include "session/job_core.hpp"
#include "session/uuid.hpp"

using namespace gs;

namespace {

std::string read_file(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}
void write_file(const std::string& p, const std::string& b) { std::ofstream(p, std::ios::binary) << b; }
std::string tmp_path(const std::string& name) {
  static const gs::test::ScopedTempDir d("gpusolver_e7a");
  return d.file(name);
}
const std::string kGolden = std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/gsol/golden_river.isol";

std::string golden_provenance(Solver& s) {
  return "{\"backend\":\"ref\",\"created\":\"2026-12-05T00:00:00Z\",\"engine\":\"hu_postflop\",\"git\":\"\","
         "\"iterations\":" + std::to_string(s.iterations()) + ",\"machine\":\"golden\",\"metrics\":{\"exploitability_pct\":" +
         gsol::num(s.exploitability_pct()) + "},\"options\":{},\"trace\":[],\"version\":\"gsol-golden-1\",\"wall_s\":0}";
}

// Every decision node instance of `a` vs the loaded `b`: max |difference| over hands present on the instance board.
double max_strategy_diff(const Solver& a, const Solver& b) {
  double worst = 0;
  for (const NodeRef r : a.decision_instances()) {
    const auto x = a.average_strategy(r), y = b.average_strategy(r);
    const TreeNode& n = a.tree().node(r.node);
    const int nh = a.num_hands(n.player);
    const BoardInstance& bi = a.layout().board(n.street, r.board);
    CardMask bm = 0;
    for (int i = 0; i < bi.num_cards; ++i) bm |= card_bit(bi.cards[size_t(i)]);
    for (int h = 0; h < nh; ++h) {
      if (a.hands(n.player)[size_t(h)].mask() & bm) continue;
      for (int act = 0; act < n.num_children; ++act)
        worst = std::max(worst, double(std::fabs(x[size_t(act) * nh + size_t(h)] - y[size_t(act) * nh + size_t(h)])));
    }
  }
  return worst;
}

}  // namespace

// summary/root with rake (gsol_format.md §4.5): exploitability is Solver::exploitability(), not
// (br0 + br1) / 2, which is short by half the expected rake; the MES - EV identity of nodeview.md §5
// still holds.
TEST(api_gsol_e7a_summary_raked) {
  TreeConfig c = gsol::golden_config();
  c.rake_rate = 0.05;
  c.rake_cap = 3;
  const ActionTree tree(c);
  const auto board = *parse_cards(gsol::kGoldenBoard);
  CardMask bm = 0;
  for (Card x : board) bm |= CardMask{1} << x;
  RefSolver s(tree, board,
              {private_hands(Range::parse(gsol::kGoldenOop), bm),
               private_hands(Range::parse(gsol::kGoldenIp), bm)});
  s.iterate(40);
  const auto sm = test::json::parse(solfile::summary_root(s));
  const double chips = sm["exploitability_chips"].num, pct = sm["exploitability_pct"].num;
  CHECK(chips >= 0);
  CHECK_EQ(chips, s.exploitability());
  CHECK_EQ(pct, s.exploitability_pct());
  CHECK_EQ(int(sm["iteration"].num), 40);
  const double ev0 = sm["ev"][0].num, ev1 = sm["ev"][1].num, mes0 = sm["mes"][0].num, mes1 = sm["mes"][1].num;
  CHECK(ev0 + ev1 < 100.0 - 0.5);  // the expected rake
  CHECK_NEAR(((mes0 - ev0) + (mes1 - ev1)) / 2, chips, 1e-5);
  CHECK(0.5 * (mes0 + mes1 - 100.0) < chips - 0.25);  // the short form
}

TEST(api_gsol_e7a_canonical_json) {
  const auto doc = gs::test::json::parse_file(std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/spot/vectors.json");
  const std::string raw = read_file(std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/spot/vectors.json");
  // The vectors file is an array of {in, out}: re-parse with the production parser and compare.
  const solfile::json::Value vs = solfile::json::parse(raw);
  CHECK(vs.as_array().size() == doc.size());
  for (const auto& v : vs.as_array()) CHECK(solfile::json::canonical(v["in"]) == v["out"].as_string());
  for (const char* g : {"S3_QsJh2h", "S3_QsJh2d", "S4_QsJh2h"}) {
    const auto spotdoc = solfile::json::parse(read_file(std::string(GPUSOLVER_SOURCE_DIR) + "/schemas/examples/" + g + ".ispot"));
    std::string want = read_file(std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/spot/" + g + ".canonical.json");
    while (!want.empty() && (want.back() == '\n' || want.back() == '\r')) want.pop_back();
    CHECK(solfile::json::canonical(spotdoc) == want);
  }
  bool threw = false;
  try {
    solfile::json::parse("{\"a\":1,\"a\":2}");
  } catch (const solfile::json::ParseError&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(api_gsol_e7a_writer_matches_golden) {
  gsol::GoldenSolve g;
  solfile::StandardInput in;
  in.solver = g.solver.get();
  in.isomorphism = false;
  in.spot_json = gsol::kGoldenSpotJson;
  in.solution_id = gsol::kGoldenSolutionId;
  in.provenance_json = golden_provenance(*g.solver);
  const std::string mine = solfile::standard_bytes(in);
  const std::string golden = read_file(kGolden);
  CHECK_EQ(mine.size(), golden.size());
  CHECK(mine == golden);
  // The atomic file writer produces the same bytes.
  const std::string f = tmp_path("golden_copy.isol");
  const api::SaveResult r = solfile::save_standard(f, in);
  CHECK(r.status.ok());
  CHECK_EQ(r.bytes, uint64_t(golden.size()));
  CHECK(read_file(f) == golden);
  std::remove(f.c_str());
}

TEST(api_gsol_e7a_reader_opens_golden) {
  api::Status st;
  auto b = solfile::open_solution(kGolden, st);
  CHECK(st.ok());
  CHECK(b != nullptr);
  if (!b) {
    std::fprintf(stderr, "  open: %s\n", st.message.c_str());
    return;
  }
  gsol::GoldenSolve g;
  api::NodeQuery q;
  q.path = "-";
  q.fields = api::kStrategy | api::kValues;
  const api::NodeView v = b->node(q);
  CHECK(v.status.ok());
  CHECK_EQ(v.iteration, uint32_t(gsol::kGoldenIterations));
  CHECK(!v.values_stale && v.values_iteration == uint32_t(gsol::kGoldenIterations));
  // Strategy within quantization of the RefSolver's, per present hand.
  const auto ref = g.solver->average_strategy(NodeRef{0, 0});
  const int nh = g.solver->num_hands(0);
  for (int h = 0; h < nh; ++h) {
    const int c = combo_index(g.solver->hands(0)[size_t(h)]);
    for (size_t a = 0; a < v.header.actions.size(); ++a)
      CHECK(std::fabs(v.strategy[a * kNumCombos + size_t(c)] - ref[a * size_t(nh) + size_t(h)]) <= 1.0 / 65535 + 1e-6);
  }
  // Root EVs (recomputed on open) within 1e-4 pot of the live solve.
  const RootValues rv = g.solver->root_values();
  CHECK_NEAR(v.seat_ev[0], rv.game_value[0], 1e-4 * 100);
  CHECK_NEAR(v.seat_ev[1], rv.game_value[1], 1e-4 * 100);
  CHECK(b->capabilities().resumable == false);
  CHECK(b->spot_json() == gsol::kGoldenSpotJson);
  // Facade: probe + open.
  const api::SolutionProbe p = api::probe_solution(kGolden);
  CHECK(p.status.ok() && p.open_bytes > 0 && p.fits_ram);
  api::Solution* s = api::solution_open(kGolden, 0, st);
  CHECK(st.ok() && s != nullptr);
  if (s) {
    api::NodeQuery nq;
    nq.path = "r:0:c:b50";
    const api::NavResult nav = s->navigate(nq);
    CHECK(nav.status.ok());
    CHECK(nav.node.header.path == "X/B50" && nav.line.size() == 3);
    CHECK(s->memory_bytes() > 0);
    gs_api_solution_release(s);
  }
}

TEST(api_gsol_e7a_turn_round_trip) {
  // Live solve with suit isomorphism on a turn root: boards section, zstd chunks, isomorphic rivers.
  test::DirectSolve live(test::kTurnSpotJson, true, 200);
  session::SaveContext ctx;
  ctx.solution_id = session::make_uuid_v7();
  ctx.progress.iteration = 200;
  ctx.progress.metrics = {{"exploitability_pct", live.solver->exploitability_pct(), 200}};
  const std::string f = tmp_path("turn.isol");
  const api::SaveResult r = solfile::save_solve(f, api::SaveMode::kStandard, *live.solver, true,
                                                test::kTurnSpotJson, "", ctx, "cpu", "{\"isomorphism\":true}");
  CHECK(r.status.ok());
  CHECK(r.solution_id == ctx.solution_id && r.bytes > 0);
  CHECK(solfile::save_solve(f + ".full", api::SaveMode::kFull, *live.solver, true, test::kTurnSpotJson, "", ctx, "cpu",
                            "{}").status.code == api::Code::kUnsupported);

  // File structure: boards present, river strategy compressed, header fields.
  const solfile::FileInfo fi = solfile::read_info(f);
  CHECK(fi.find("boards") != nullptr && fi.find("strategy/turn") && fi.find("strategy/river"));
  CHECK(fi.find("strategy/flop") == nullptr);
  CHECK(fi.header["layout"]["isomorphism"].as_bool());
  CHECK(fi.header["layout"]["boards_fingerprint"].as_string().rfind("fnv1a64:", 0) == 0);
  CHECK(fi.header["provenance"]["backend"].as_string() == "cpu");
  CHECK(fi.header["provenance"]["options"]["isomorphism"].as_bool());
  {
    const std::string sec = solfile::read_section(fi, *fi.find("strategy/river"));
    const uint32_t chunks = *reinterpret_cast<const uint32_t*>(sec.data() + 8);
    CHECK(chunks >= 1);
    CHECK(sec[16 + 28] == 1);  // first chunk zstd
  }
  // Deterministic: a second save of the same state (same id) is byte-identical.
  {
    solfile::StandardInput in;
    in.solver = live.solver.get();
    in.isomorphism = true;
    in.spot_json = test::kTurnSpotJson;
    in.solution_id = ctx.solution_id;
    in.provenance_json = fi.header["provenance"].is_object() ? solfile::json::canonical(fi.header["provenance"]) : "{}";
    CHECK(solfile::standard_bytes(in) == read_file(f));
  }

  // Probe: header only, estimate >= the real footprint's arena.
  const api::SolutionProbe p = api::probe_solution(f);
  CHECK(p.status.ok());
  CHECK(p.open_bytes >= live.solver->arena_bytes());

  // Open and compare.
  api::Status st;
  auto b = solfile::open_solution(f, st);
  CHECK(st.ok() && b);
  if (!b) {
    std::fprintf(stderr, "  open: %s\n", st.message.c_str());
    return;
  }
  CHECK(b->memory_bytes() > 0 && p.open_bytes >= b->memory_bytes() && p.open_bytes < 2 * b->memory_bytes() + (16u << 20));
  std::printf("  turn round trip: %llu bytes on disk, open estimate %.1f MB, opened %.1f MB\n",
              (unsigned long long)r.bytes, p.open_bytes / 1e6, b->memory_bytes() / 1e6);
  // Navigation equal on live and loaded (strategies within quantization), root EVs within 1e-4 pot.
  nav::Navigator live_nav(*live.solver, live.spot.board, true, live.spot.meta);
  nav::RootValueSource lv(*live.solver);
  lv.refresh();
  live_nav.set_value_source(&lv);
  double worst = 0;
  for (const char* path : {"-", "X", "X/B50", "X/X/D3d", "X/X/D3c/X", "X/B50/C/DKd/X/B150", "X/X/DTd/X/B75"}) {
    api::NodeQuery q;
    q.path = path;
    q.fields = api::kStrategy | api::kReach | api::kValues;
    const api::NavResult a = live_nav.navigate(q, 200), c = b->navigate(q);
    CHECK(a.status.ok() && c.status.ok());
    CHECK(a.node.resolved_path == c.node.resolved_path);
    // present = reach > 0: a combo whose reach is below the u16 step may drop out after quantization.
    for (size_t i = 0; i < a.node.present.size() && i < c.node.present.size(); ++i) {
      CHECK(!c.node.present[i] || a.node.present[i]);
      if (a.node.reach[i] > 1e-3) CHECK(c.node.present[i]);
    }
    CHECK_EQ(a.line.size(), c.line.size());
    for (size_t i = 0; i < a.node.strategy.size() && i < c.node.strategy.size(); ++i)
      worst = std::max(worst, double(std::fabs(a.node.strategy[i] - c.node.strategy[i])));
    if (std::string(path) == "-") {
      CHECK_NEAR(a.node.seat_ev[0], c.node.seat_ev[0], 1e-4 * 100);
      CHECK_NEAR(a.node.seat_ev[1], c.node.seat_ev[1], 1e-4 * 100);
      std::printf("  root EV live %.6f / %.6f, loaded %.6f / %.6f\n", a.node.seat_ev[0], a.node.seat_ev[1],
                  c.node.seat_ev[0], c.node.seat_ev[1]);
    }
  }
  CHECK(worst <= 1.0 / 65535 + 1e-6);

  // Every decision node instance: direct solver comparison through a second open (CpuSolver internals).
  {
    test::DirectSolve fresh(test::kTurnSpotJson, true, 0);
    const solfile::FileInfo fi2 = solfile::read_info(f);
    solfile::load_strategies(fi2, *fresh.solver);
    const double d = max_strategy_diff(*live.solver, *fresh.solver);
    std::printf("  max strategy difference over all instances: %.3g (u16 step %.3g)\n", d, 1.0 / 65535);
    CHECK(d <= 1.0 / 65535 + 1e-6);
    const RootValues a = live.solver->root_values(), c = fresh.solver->root_values();
    CHECK_NEAR(a.game_value[0], c.game_value[0], 1e-4 * 100);
    CHECK_NEAR(fresh.solver->exploitability_pct(), live.solver->exploitability_pct(), 0.01);
  }

  // A loaded solution saves again and that file opens.
  session::SaveContext ctx2;
  ctx2.solution_id = ctx.solution_id;
  const api::SaveResult r2 = b->save(f + ".again", api::SaveMode::kStandard, ctx2);
  CHECK(r2.status.ok());
  {
    // The re-save keeps the solve's summary/root (iteration, metrics) instead of recomputing it from a
    // rebuilt solver that never iterated.
    const solfile::FileInfo again = solfile::read_info(f + ".again");
    CHECK(solfile::read_section(again, *again.find("summary/root")) == solfile::read_section(fi, *fi.find("summary/root")));
    CHECK(solfile::json::canonical(again.header["provenance"]) == solfile::json::canonical(fi.header["provenance"]));
  }
  auto b2 = solfile::open_solution(f + ".again", st);
  CHECK(b2 != nullptr && st.ok());
  if (b2) {
    CHECK_EQ(b2->iteration(), 200u);
    api::NodeQuery q;
    q.path = "-";
    CHECK(b2->navigate(q).node.iteration == 200);
  }
  CHECK(!solfile::save_standard("/nonexistent-dir/x.isol", [&] {
           solfile::StandardInput in;
           in.solver = live.solver.get();
           in.spot_json = test::kTurnSpotJson;
           in.solution_id = ctx.solution_id;
           return in;
         }()).status.ok());
  std::remove((f + ".again").c_str());
  std::remove(f.c_str());
}

namespace {
// The turn golden spot with other ranges.
std::string turn_spot_with_ranges(const std::string& bb, const std::string& btn) {
  // The golden's seats are [BB, BTN], each {"id", "range", "stack"} in canonical (sorted) member order.
  std::string s = gsol::kTurnGoldenSpotJson;
  const std::string k = "\"range\":\"";
  size_t a = s.find(k, s.find("\"seats\"")) + k.size();
  s.replace(a, s.find('"', a) - a, bb);
  a = s.find(k, a) + k.size();
  s.replace(a, s.find('"', a) - a, btn);
  return s;
}

// W0's golden writer rules (tools/gsol_golden/gsol_v2.hpp strategy_section: one raw chunk, first_record 0)
// applied to every board instance of the layout. "" when the raw records reach the compression threshold
// (the W0 writer stores raw chunks only).
std::string w0_strategy_section(const Solver& s, Street street) {
  std::string raw;
  uint32_t records = 0;
  const TreeLayout& L = s.layout();
  for (uint32_t i = 0; i < s.tree().size(); ++i) {
    const TreeNode& n = s.tree().node(i);
    if (n.kind != NodeKind::kDecision || n.street != street) continue;
    const int k = n.num_children, nh = s.num_hands(n.player);
    for (int b = 0; b < L.num_boards(street); ++b) {
      const auto st = s.average_strategy(NodeRef{i, b});
      const BoardInstance& bi = L.board(street, b);
      CardMask bm = 0;
      for (int c = 0; c < bi.num_cards; ++c) bm |= card_bit(bi.cards[size_t(c)]);
      for (int h = 0; h < nh; ++h) {
        if (s.hands(n.player)[size_t(h)].mask() & bm) continue;
        uint16_t q[256];
        gsol::quantize_u16(st.data() + h, size_t(nh), k, q);
        for (int a = 0; a + 1 < k; ++a) gsol::put_le<uint16_t>(raw, q[a]);
      }
      ++records;
    }
  }
  if (raw.size() >= solfile::kChunkMinCompress) return "";
  std::string b;
  gsol::put_le<uint32_t>(b, 1);  // quant u16 + reserved
  gsol::put_le<uint32_t>(b, records);
  gsol::put_le<uint32_t>(b, 1);
  gsol::put_le<uint32_t>(b, 0);
  gsol::put_le<uint64_t>(b, 48);
  gsol::put_le<uint64_t>(b, raw.size());
  gsol::put_le<uint64_t>(b, raw.size());
  gsol::put_le<uint32_t>(b, 0);  // first record
  gsol::put_le<uint32_t>(b, 0);  // codec raw + reserved
  return b + raw;
}
}  // namespace

TEST(api_gsol_e7a_leading_empty_records) {
  // A street whose first records have no present hands (the actor's whole range is blocked by river instance
  // 0 = 2c): they belong to chunk 0, which starts at record 0 (gsol_format.md §4.4), and the file reopens.
  struct Case {
    const char* bb;
    const char* btn;
    bool iso;
  };
  for (const Case c : {Case{"Ac2c", "KsKh", false}, Case{"2c2d", "KsKh", false}, Case{"2c2d,2c2h", "KsKh,AhKh", false},
                       Case{"Ac2c", "AA,KK,QQ,JJ,TT,AKs,AQs,KQs,QJs,JTs,T9s,AKo,KJo", false},
                       Case{"Ac2c", "AA,KK,QQ,JJ,TT,AKs,AQs,KQs,QJs,JTs,T9s,AKo,KJo", true}}) {
    const std::string spot = turn_spot_with_ranges(c.bb, c.btn);
    const solfile::HuSpot hs = solfile::compile_hu_spot(spot);
    const ActionTree tree(hs.config);
    const CardMask bm = mask_of(hs.board);
    RefSolverOptions o;
    o.use_isomorphism = c.iso;
    RefSolver s(tree, hs.board, {private_hands(hs.ranges[0], bm), private_hands(hs.ranges[1], bm)}, o);
    s.iterate(20);
    CHECK(card_string(s.layout().board(Street::kRiver, 0).cards[4]) == "2c");
    // River decision nodes: the first record is BB's (to act first) on instance 0, every hand blocked.
    for (Street st : {Street::kTurn, Street::kRiver}) {
      const std::string sec = solfile::strategy_section(s, st);
      CHECK(sec.size() >= 48);
      CHECK_EQ(*reinterpret_cast<const uint32_t*>(sec.data() + 16 + 24), 0u);  // chunk 0 first_record
      const std::string w0 = w0_strategy_section(s, st);
      if (!w0.empty()) CHECK(sec == w0);  // byte for byte with W0's writer rules (raw chunks)
    }
    solfile::StandardInput in;
    in.solver = &s;
    in.isomorphism = c.iso;
    in.spot_json = spot;
    in.solution_id = "01937a2b-4c5d-7e6f-8a9b-0c1d2e3f4a5d";
    const std::string f = tmp_path("leading_empty.isol");
    const api::SaveResult r = solfile::save_standard(f, in);
    CHECK(r.status.ok());
    api::Status st;
    auto b = solfile::open_solution(f, st);
    CHECK(st.ok() && b);
    if (!st.ok()) std::fprintf(stderr, "  %s/%s: %s\n", c.bb, c.btn, st.message.c_str());
    if (b) {
      test::DirectSolve fresh(spot, c.iso, 0);
      solfile::load_strategies(solfile::read_info(f), *fresh.solver);
      CHECK(max_strategy_diff(s, *fresh.solver) <= 1.0 / 65535 + 1e-6);
    }
    std::remove(f.c_str());
  }
}

TEST(api_gsol_e7a_fingerprint_mismatch) {
  // E8: solution_open uses the stored `tree` section (verified against header tree.fingerprint), not a
  // rebuild from spot defaults. A corrupt tree section / fingerprint mismatch is kFormat; a valid stored
  // tree that differs from spot's default sizes opens using the stored tree.
  gsol::GoldenSolve g;
  solfile::StandardInput in;
  in.solver = g.solver.get();
  in.spot_json = gsol::kGoldenSpotJson;
  const std::string from = "\"bet\":\"50\",\"raise\":\"\",\"seat\":\"BB\"";
  const size_t at = in.spot_json.find(from);
  CHECK(at != std::string::npos);
  in.spot_json.replace(at, from.size(), "\"bet\":\"75\",\"raise\":\"\",\"seat\":\"BB\"");
  in.solution_id = gsol::kGoldenSolutionId;
  const std::string f = tmp_path("mismatch.isol");
  CHECK(solfile::save_standard(f, in).status.ok());
  api::Status st;
  // Valid stored tree (B50) opens even though spot defaults say 75% (E8 stored-tree load path).
  {
    auto b = solfile::open_solution(f, st);
    CHECK(st.ok() && b != nullptr);
    if (b) {
      api::NodeQuery q;
      q.path = "-";
      const api::NavResult nav = b->navigate(q);
      CHECK(nav.status.ok() && nav.node.header.actions.size() == 2);
      CHECK(nav.node.header.actions[1].token == "B50");
    }
  }
  // Corrupting the header's tree.fingerprint (mismatch against stored tree section) -> kFormat.
  {
    std::string bytes = read_file(f);
    const size_t fp_pos = bytes.find("fnv1a64:");
    CHECK(fp_pos != std::string::npos);
    bytes[fp_pos + 8] = bytes[fp_pos + 8] == '0' ? '1' : '0';
    write_file(f, bytes);
    CHECK(solfile::open_solution(f, st) == nullptr);
    CHECK(st.code == api::Code::kFormat);
    CHECK(st.message.find("fingerprint") != std::string::npos);
    CHECK(api::solution_open(f, 0, st) == nullptr && st.code == api::Code::kFormat);
  }
  // Ranges changed: hands mismatch -> kFormat.
  in.spot_json = gsol::kGoldenSpotJson;
  const std::string rf = "\"range\":\"AA,KK,AJs,QJs,A5s\"";
  in.spot_json.replace(in.spot_json.find(rf), rf.size(), "\"range\":\"AA,KK,AJs,QJs\"");
  CHECK(solfile::save_standard(f, in).status.ok());
  CHECK(solfile::open_solution(f, st) == nullptr && st.code == api::Code::kFormat);
  std::remove(f.c_str());
}

TEST(api_gsol_e7a_corrupt_never_crashes) {
  // Truncations and byte flips of a turn file (zstd chunks, boards): every open returns a status; truncation
  // and header damage are always errors.
  test::DirectSolve live(test::kTurnSpotJson, true, 30);
  solfile::StandardInput in;
  in.solver = live.solver.get();
  in.isomorphism = true;
  in.spot_json = test::kTurnSpotJson;
  in.solution_id = gsol::kGoldenSolutionId;
  const std::string good = solfile::standard_bytes(in);
  const solfile::FileInfo fi = [&] {
    write_file(tmp_path("good.isol"), good);
    return solfile::read_info(tmp_path("good.isol"));
  }();
  const std::string f = tmp_path("corrupt.isol");
  std::mt19937 rng(11);
  int opened = 0, rejected = 0;
  // Truncations (always rejected).
  for (int i = 0; i < 60; ++i) {
    const size_t len = i < 20 ? size_t(i) * 7 : size_t(rng() % good.size());
    write_file(f, good.substr(0, len));
    api::Status st;
    auto b = solfile::open_solution(f, st);
    CHECK(b == nullptr && !st.ok());
    ++rejected;
  }
  // Byte flips anywhere (data damage may still decode to a valid file; it must never crash).
  for (int i = 0; i < 400; ++i) {
    std::string bad = good;
    const int flips = 1 + int(rng() % 4);
    for (int j = 0; j < flips; ++j) {
      // Bias half the flips into the header + section tables, half anywhere.
      const size_t pos = (rng() & 1) ? size_t(rng() % std::min<size_t>(good.size(), fi.data_start + 256))
                                     : size_t(rng() % good.size());
      bad[pos] = char(bad[pos] ^ char(1 + rng() % 255));
    }
    write_file(f, bad);
    api::Status st;
    auto b = solfile::open_solution(f, st);
    if (b) {
      ++opened;
      api::NodeQuery q;
      q.path = "X/X/D3d";
      b->navigate(q);
    } else {
      CHECK(!st.ok());
      CHECK(st.code == api::Code::kFormat || st.code == api::Code::kUnsupported || st.code == api::Code::kOutOfMemory);
      ++rejected;
    }
  }
  std::printf("  corrupt files: %d rejected, %d opened (data-only damage)\n", rejected, opened);
  std::remove(f.c_str());
  std::remove(tmp_path("good.isol").c_str());
  api::Status st;
  CHECK(solfile::open_solution("/nonexistent/x.isol", st) == nullptr && st.code == api::Code::kIo);
}

TEST(api_gsol_e7a_gsol1_refused) {
  // MC0b: a gs.sol/1 file (version 1) no longer opens; the status says it was made by an older version.
  // Version 2 with a gs.sol/1 header schema, and a gs.sol/2 header for another game, are refused too.
  test::DirectSolve live(test::kTurnSpotJson, true, 5);
  solfile::StandardInput in;
  in.solver = live.solver.get();
  in.isomorphism = true;
  in.spot_json = test::kTurnSpotJson;
  in.solution_id = gsol::kGoldenSolutionId;
  const std::string good = solfile::standard_bytes(in);
  const std::string f = tmp_path("old.isol");
  std::string v1 = good;
  v1[6] = 1;  // the version word after "GSSOL\0"
  write_file(f, v1);
  api::Status st;
  CHECK(solfile::open_solution(f, st) == nullptr);
  CHECK(st.code == api::Code::kFormat && st.message.find("older version") != std::string::npos);
  for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
           {"\"gs.sol/2\"", "\"gs.sol/1\""}, {"\"hu_postflop\"", "\"hu_postflip\""}}) {
    std::string bad = good;
    const size_t at = bad.find(from);
    CHECK(at != std::string::npos && at < 4096);
    bad.replace(at, from.size(), to);  // same length: the header stays valid JSON at the same size
    write_file(f, bad);
    api::Status s2;
    CHECK(solfile::open_solution(f, s2) == nullptr && s2.code == api::Code::kFormat);
  }
  std::remove(f.c_str());
}

TEST(api_gsol_e7a_save_on_worker) {
  // JobCore worker path: Build -> Go -> Finished -> Job save hook (E7a) -> solution_open via the facade.
  api::Status st;
  session::JobCoreOptions jo;
  jo.fixed_batch = 25;
  test::EngineTestBackend* raw = nullptr;
  auto core = session::JobCore::create(
      "hu_postflop_test",
      [&](const std::string&, api::Status&) -> std::unique_ptr<session::SolveBackend> {
        auto b = std::make_unique<test::EngineTestBackend>();
        raw = b.get();
        return b;
      },
      st, jo);
  CHECK(core != nullptr);
  if (!core) return;
  CHECK(core->build(test::kTurnSpotJson, {}).ok());
  auto wait = [&](api::JobState s) {
    for (int i = 0; i < 30000 && core->state() != s; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return core->state() == s;
  };
  CHECK(wait(api::JobState::kReady));
  api::Targets t;
  t.max_iterations = 100;
  t.target_metric = 0;
  CHECK(core->go(t).ok());
  CHECK(wait(api::JobState::kFinished));
  const std::string f = tmp_path("worker.isol");
  const api::SaveResult r = core->save(f, api::SaveMode::kStandard);
  CHECK(r.status.ok());
  if (!r.status.ok()) std::fprintf(stderr, "  save: %s\n", r.status.message.c_str());
  CHECK(r.solution_id.size() == 36 && r.solution_id[14] == '7');
  const solfile::FileInfo fi = solfile::read_info(f);
  CHECK(fi.header["solution_id"].as_string() == r.solution_id);
  CHECK(fi.header["provenance"]["iterations"].as_int() == 100);
  CHECK(fi.header["provenance"]["trace"].is_array());
  CHECK(fi.header["provenance"]["metrics"]["exploitability_pct"].is_number());

  // Live root values (worker) vs reopened.
  api::NavResult live;
  api::NodeQuery q;
  q.path = "-";
  q.fields = api::kStrategy | api::kValues;
  CHECK(core->query(core->generation(), 0, [&](session::SolveBackend& b) { live = b.navigate(q); }) == api::Code::kOk);
  api::Solution* s = api::solution_open(f, 0, st);
  CHECK(st.ok() && s);
  if (s) {
    const api::NavResult loaded = s->navigate(q);
    CHECK(loaded.status.ok());
    CHECK_NEAR(loaded.node.seat_ev[0], live.node.seat_ev[0], 1e-4 * 100);
    CHECK_NEAR(loaded.node.seat_ev[1], live.node.seat_ev[1], 1e-4 * 100);
    CHECK(loaded.node.iteration == 100);
    for (size_t i = 0; i < live.node.strategy.size(); ++i)
      CHECK(std::fabs(live.node.strategy[i] - loaded.node.strategy[i]) <= 1.0 / 65535 + 1e-6);
    CHECK(s->spot_json() == solfile::compile_hu_spot(test::kTurnSpotJson).canonical_json);
    gs_api_solution_release(s);
  }
  core->shutdown();
  std::remove(f.c_str());
}

TEST(api_gsol_e7a_turn_golden) {
  // tests/fixtures/gsol/golden_turn.isol: boards section, isomorphic instances, zstd chunks (pinned zstd).
  const std::string path = std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/gsol/golden_turn.isol";
  const std::string committed = read_file(path);
  gsol::TurnGoldenSolve g;
  const std::string now = gsol::turn_golden_bytes(g);
  CHECK_EQ(now.size(), committed.size());
  CHECK(now == committed);
  // Independent structural parse (W0's reader) + the production reader.
  const gsol::Parsed p = gsol::parse(committed);
  CHECK_EQ(p.version, 2u);
  const solfile::FileInfo fi = solfile::read_info(path);
  CHECK_EQ(fi.data_start, uint64_t(p.data_start));
  const std::string boards = solfile::read_section(fi, *fi.find("boards"));
  CHECK_EQ(*reinterpret_cast<const uint32_t*>(boards.data()), 0u);  // turn root: no turn instances
  const uint32_t rivers = *reinterpret_cast<const uint32_t*>(boards.data() + 4);
  CHECK_EQ(rivers, uint32_t(g.solver->layout().num_boards(Street::kRiver)));
  CHECK_EQ(boards.size(), size_t(8 + 5 * rivers));
  CHECK(rivers < 48);  // isomorphism merged rivers
  const std::string river = solfile::read_section(fi, *fi.find("strategy/river"));
  CHECK(river[16 + 28] == 1);  // zstd chunk
  api::Status st;
  auto b = solfile::open_solution(path, st);
  CHECK(st.ok() && b);
  if (!b) return;
  // Every strategy within the u16 step of the RefSolver's.
  test::DirectSolve fresh(gsol::kTurnGoldenSpotJson, true, 0);
  solfile::load_strategies(fi, *fresh.solver);
  CHECK(max_strategy_diff(*g.solver, *fresh.solver) <= 1.0 / 65535 + 1e-6);
  api::NodeQuery q;
  q.path = "r:0:c:c:3d";  // Pio id through an isomorphic river card
  const api::NavResult nav = b->navigate(q);
  CHECK(nav.status.ok() && nav.node.header.path == "X/X/D3d" && nav.node.resolved_path == "X/X/D3c");

  // The facade's loaded Solution serves every E3 query through the navigator.
  api::Solution* sol = api::solution_open(path, 0, st);
  CHECK(st.ok() && sol);
  if (!sol) return;
  const api::ChanceView cv = sol->chance("X/X");
  int iso = 0;
  for (const auto& c : cv.cards) iso += c.state == api::CardState::kIsomorphic;
  CHECK(cv.status.ok() && cv.cards.size() == 52 && iso == 13);
  api::Status ps;
  CHECK(sol->canonical_path("r:0:c:c:3d:c:b75", ps) == "X/X/D3d/X/B75" && ps.ok());
  const api::LineResult ln = sol->line("X/X/D3d/X/B75");
  CHECK(ln.status.ok() && ln.nodes.size() == 6 && ln.nodes[2].kind == api::NodeKind::kChance);
  CHECK(ln.nodes[3].action_freq.size() == ln.nodes[3].actions.size());
  api::NodeQuery nq;
  nq.path = "X/X/D3d/X/B75";
  nq.fields = api::kStrategy | api::kReach;
  nq.epoch = 3;
  const api::NodeView nv = sol->node(nq);
  CHECK(nv.status.ok() && nv.resolved_path == "X/X/D3c/X/B75" && nv.strategy.size() == 3 * size_t(kNumCombos));
  sol->cancel_before(5);
  CHECK(sol->node(nq).status.code == api::Code::kCancelled);
  nq.path = "X/X/D3d/X/B76";
  nq.epoch = 0;
  const api::NodeView bad = sol->node(nq);
  CHECK(bad.status.code == api::Code::kNotFound && bad.status.location == "B76" && bad.strategy.empty());
  gs_api_solution_release(sol);
}
