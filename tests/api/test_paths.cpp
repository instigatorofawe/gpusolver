// Contract C4: node path vectors (tests/fixtures/path, generated from the engine's ActionTree by
// tools/path_vectors/make_path_vectors.py) checked against the facade. W0 runs them on the stub backend,
// whose S3-like tree is a subset of the engine tree (one raise per street), so only vectors whose path
// exists in the stub are compared; E3 runs the same test on the real navigation with every vector required.
// api_path_vectors_engine_resolution recomputes every vector's `resolved` and `perm` with the engine's own
// isomorphism (next_card_outcomes on the spot's ranges), so the generator cannot drift from the engine.
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/range.hpp"
#include "mini_json.hpp"

using namespace gs::api;

namespace {
std::string fixture(const std::string& rel) { return std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel; }

std::string read_file(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), {});
}

void run_vectors(const std::string& name, size_t min_matched) {
  const std::string spot_doc = read_file(fixture("schemas/examples/" + name + ".ispot"));
  Status st;
  Job* job = job_create("hu_postflop_stub", st);
  CHECK(job != nullptr);
  if (!job) return;
  CHECK(job->build(spot_doc, {}).ok());  // the stub's tolerant scanner reads board/pot/stack from the doc
  for (int i = 0; i < 5000 && job->progress(0).state != JobState::kReady; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  Solution* sol = job->solution();
  CHECK(sol != nullptr);
  if (!sol) {
    gs_api_job_release(job);
    return;
  }
  const auto doc = gs::test::json::parse_file(fixture("tests/fixtures/path/" + name + ".json"));
  const auto& vs = doc["vectors"];
  size_t matched = 0, absent = 0;
  for (size_t i = 0; i < vs.size(); ++i) {
    const auto& v = vs[i];
    NodeQuery q;
    q.path = v["display"].str;
    q.fields = 0;
    q.with_line = false;
    const NavResult nav = sol->navigate(q);
    if (nav.status.code == Code::kNotFound) {  // outside the stub's smaller tree
      ++absent;
      continue;
    }
    CHECK(nav.status.ok());
    ++matched;
    const bool ok_pio = nav.node.header.pio_id == v["pio"].str;
    const bool ok_res = nav.node.resolved_path == v["resolved"].str;
    if (!ok_pio || !ok_res)
      std::fprintf(stderr, "  %s: pio %s (want %s) resolved %s (want %s)\n", v["display"].str.c_str(),
                   nav.node.header.pio_id.c_str(), v["pio"].str.c_str(), nav.node.resolved_path.c_str(),
                   v["resolved"].str.c_str());
    CHECK(ok_pio);
    CHECK(ok_res);
    Status ps;
    CHECK(sol->canonical_path(v["pio"].str, ps) == v["display"].str);
    CHECK(ps.ok());
  }
  std::printf("  %s: %zu vectors matched, %zu outside the stub tree\n", name.c_str(), matched, absent);
  CHECK(matched >= min_matched);
  gs_api_solution_release(sol);
  gs_api_job_release(job);
}

// Display path -> (resolved path, perm) through gs::next_card_outcomes: for each D step, the display card is
// mapped through perm; if the engine instantiates it, it is its own representative, otherwise the engine's
// IsoChild names the representative and perm composes with that suit transposition.
void run_engine_resolution(const std::string& name) {
  const auto spot_doc = gs::test::json::parse_file(fixture("schemas/examples/" + name + ".ispot"));
  const auto& spot = spot_doc["spot"];
  const auto root = *gs::parse_cards(spot["start"]["board"].str);
  const int root_n = int(root.size());
  std::array<std::vector<gs::Hole>, 2> hands;
  std::array<std::vector<float>, 2> weights;
  for (int s = 0; s < 2; ++s) {
    const std::string id = spot["players"][size_t(s)]["id"].str;
    const auto ph = gs::private_hands(gs::Range::parse(spot["ranges"][id].str), gs::mask_of(root));
    hands[s] = ph.hands;
    weights[s] = ph.weights;
  }
  std::map<std::vector<gs::Card>, gs::ChanceOutcomes> memo;  // per solved board
  auto outcomes = [&](const std::vector<gs::Card>& b) -> const gs::ChanceOutcomes& {
    auto it = memo.find(b);
    if (it == memo.end()) it = memo.emplace(b, gs::next_card_outcomes(b, hands, weights, true, root_n)).first;
    return it->second;
  };
  const char* suits = "cdhs";
  const auto doc = gs::test::json::parse_file(fixture("tests/fixtures/path/" + name + ".json"));
  const auto& vs = doc["vectors"];
  size_t checked = 0, permuted = 0, bad = 0;
  for (size_t i = 0; i < vs.size(); ++i) {
    const std::string display = vs[i]["display"].str;
    std::array<int, 4> perm{0, 1, 2, 3};
    std::vector<gs::Card> board = root;
    std::string resolved;
    std::stringstream ss(display == "-" ? std::string() : display);
    std::string tok;
    while (std::getline(ss, tok, '/')) {
      if (tok[0] == 'D') {
        const gs::Card d = (*gs::parse_cards(tok.substr(1)))[0];
        const gs::Card c = gs::make_card(gs::rank_of(d), perm[size_t(gs::suit_of(d))]);
        const gs::ChanceOutcomes& co = outcomes(board);
        gs::Card r = gs::kNoCard;
        for (gs::Card x : co.dealt)
          if (x == c) r = c;
        for (const auto& iso : co.iso)
          if (iso.card == c) r = co.dealt[iso.rep];
        CHECK(r != gs::kNoCard);
        if (r == gs::kNoCard) return;
        if (r != c) {
          const int a = gs::suit_of(c), b = gs::suit_of(r);
          for (int& p : perm) p = p == a ? b : p == b ? a : p;
        }
        board.push_back(r);
        tok = "D" + gs::card_string(r);
      }
      resolved += (resolved.empty() ? "" : "/") + tok;
    }
    if (resolved.empty()) resolved = "-";
    std::string perm_s;
    for (int p : perm) perm_s.push_back(suits[p]);
    const bool ok = resolved == vs[i]["resolved"].str && perm_s == vs[i]["perm"].str;
    if (!ok && ++bad <= 5)
      std::fprintf(stderr, "  %s: engine resolves %s perm %s, vector says %s perm %s\n", display.c_str(),
                   resolved.c_str(), perm_s.c_str(), vs[i]["resolved"].str.c_str(), vs[i]["perm"].str.c_str());
    CHECK(ok);
    ++checked;
    permuted += perm_s != "cdhs";
  }
  std::printf("  %s: %zu vectors match the engine's resolution (%zu permuted)\n", name.c_str(), checked, permuted);
  CHECK(checked == vs.size());
}
}  // namespace

TEST(api_path_vectors_S3_QsJh2h) { run_vectors("S3_QsJh2h", 1000); }
TEST(api_path_vectors_S3_QsJh2d) { run_vectors("S3_QsJh2d", 800); }
TEST(api_path_vectors_engine_resolution) {
  run_engine_resolution("S3_QsJh2h");
  run_engine_resolution("S3_QsJh2d");
}
