// Contract C9: the golden gs.sol/2 file (tests/fixtures/gsol/golden_river.isol, docs/design/gsol_format.md).
// 1. The committed golden equals what the hand-made writer produces today (byte for byte), so the format
//    cannot drift silently; E7a's production writer must pass the same comparison.
// 2. An independent read-back: header fields, section table, alignment, tree fingerprint against a tree
//    rebuilt from the spot's config, hands, and u16 strategies within quantization of the solver's.
#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

#include "../test_framework.hpp"
#include "golden.hpp"
#include "mini_json.hpp"

using namespace gs;

namespace {
std::string read_file(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}
const std::string kGolden = std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/gsol/golden_river.isol";
}  // namespace

TEST(api_gsol_golden_reproducible) {
  const std::string committed = read_file(kGolden);
  CHECK(!committed.empty());
  gsol::GoldenSolve g;
  const std::string now = gsol::golden_bytes(g);
  CHECK_EQ(now.size(), committed.size());
  CHECK(now == committed);
}

TEST(api_gsol_golden_read_back) {
  const std::string file = read_file(kGolden);
  const gsol::Parsed p = gsol::parse(file);
  CHECK_EQ(p.version, 2u);
  CHECK_EQ(p.data_start % 64, size_t(0));
  const auto h = gs::test::json::parse(p.header);
  CHECK(h["schema"].str == "gs.sol/2");
  CHECK(h["game"].str == "hu_postflop");
  CHECK(h["seats"].num == 2);
  CHECK(h["save_mode"].str == "standard");
  CHECK(h["solution_id"].str.size() == 36 && h["solution_id"].str[14] == '7');
  CHECK(h["spot"]["schema"].str == "gs.spot/2");
  CHECK(h["spot"]["start"]["board"].str == "QsJh2h8d3c");
  CHECK(h["provenance"]["engine"].str == "hu_postflop");

  // Section table: aligned, inside the file, required sections present.
  std::map<std::string, std::string> sec;
  const auto& table = h["sections"];
  for (size_t i = 0; i < table.size(); ++i) {
    const auto& s = table[i];
    const size_t off = size_t(s["offset"].num), len = size_t(s["length"].num);
    CHECK_EQ(off % 64, size_t(0));
    CHECK(p.data_start + off + len <= file.size());
    sec[s["name"].str] = file.substr(p.data_start + off, len);
  }
  for (const char* r : {"tree", "hands", "strategy/river", "summary/root"}) CHECK(sec.count(r) == 1);

  // Tree: fingerprint and node count match a tree rebuilt from the spot's config.
  gsol::GoldenSolve g;
  const std::string tree = gsol::tree_section(g.tree);
  CHECK(sec["tree"] == tree);
  CHECK(h["tree"]["fingerprint"].str == "fnv1a64:" + gsol::hex64(gsol::fnv1a64(tree.data(), tree.size())));
  CHECK_EQ(size_t(h["tree"]["nodes"].num), g.tree.size());
  CHECK_EQ(gsol::get_le<uint32_t>(sec["tree"], 0), uint32_t(g.tree.size()));
  // The root record: no parent, decision, river (3), actor 0.
  CHECK_EQ(gsol::get_le<uint32_t>(sec["tree"], 4), 0xFFFFFFFFu);
  CHECK_EQ(gsol::get_le<uint8_t>(sec["tree"], 8), uint8_t(0));
  CHECK_EQ(gsol::get_le<uint8_t>(sec["tree"], 9), uint8_t(3));
  CHECK_EQ(gsol::get_le<int32_t>(sec["tree"], 4 + 24), int32_t(100));  // pot

  // Hands: the solver's order, 1326 indices, weights.
  const std::string& hs = sec["hands"];
  size_t off = 0;
  std::array<std::vector<int>, 2> hands;
  for (int pl = 0; pl < 2; ++pl) {
    const uint32_t n = gsol::get_le<uint32_t>(hs, off);
    off += 4;
    CHECK_EQ(n, uint32_t(g.solver->num_hands(pl)));
    for (uint32_t i = 0; i < n; ++i, off += 2) hands[pl].push_back(gsol::get_le<uint16_t>(hs, off));
    for (uint32_t i = 0; i < n; ++i, off += 4) CHECK_EQ(gsol::get_le<float>(hs, off), g.solver->initial_weights(pl)[i]);
    for (uint32_t i = 0; i < n; ++i) CHECK_EQ(hands[pl][i], combo_index(g.solver->hands(pl)[i]));
  }
  CHECK_EQ(off, hs.size());

  // Strategy: one raw chunk; every decision node, present hands, k-1 u16 values within 1/65535.
  const std::string& st = sec["strategy/river"];
  CHECK_EQ(gsol::get_le<uint8_t>(st, 0), uint8_t(1));
  const uint32_t records = gsol::get_le<uint32_t>(st, 4), chunks = gsol::get_le<uint32_t>(st, 8);
  CHECK_EQ(chunks, 1u);
  const uint64_t data_off = gsol::get_le<uint64_t>(st, 16), stored = gsol::get_le<uint64_t>(st, 24);
  CHECK_EQ(gsol::get_le<uint8_t>(st, 44), uint8_t(0));  // codec raw
  CHECK_EQ(data_off + stored, st.size());
  size_t q = data_off;
  uint32_t seen = 0;
  CardMask bm = 0;
  for (Card c : g.board) bm |= CardMask{1} << c;
  double max_err = 0;
  for (uint32_t i = 0; i < g.tree.size(); ++i) {
    const TreeNode& n = g.tree.node(i);
    if (n.kind != NodeKind::kDecision) continue;
    ++seen;
    const int k = n.num_children, nh = g.solver->num_hands(n.player);
    const auto ref = g.solver->average_strategy(NodeRef{i, 0});
    for (int hnd = 0; hnd < nh; ++hnd) {
      if (g.solver->hands(n.player)[hnd].mask() & bm) continue;
      uint32_t sum = 0;
      for (int a = 0; a + 1 < k; ++a, q += 2) {
        const uint16_t v = gsol::get_le<uint16_t>(st, q);
        sum += v;
        max_err = std::max(max_err, std::fabs(v / 65535.0 - ref[size_t(a) * nh + hnd]));
      }
      CHECK(sum <= 65535u);
      max_err = std::max(max_err, std::fabs((65535 - sum) / 65535.0 - ref[size_t(k - 1) * nh + hnd]));
    }
  }
  CHECK_EQ(seen, records);
  CHECK_EQ(q, st.size());
  // Largest-remainder rounding: every action, the remainder included, within one unit (plus the float
  // strategy's deviation of its row sum from 1).
  CHECK(max_err <= 1.0 / 65535 + 1e-6);

  // Summary: root EVs sum to the pot (no rake), exploitability small after 300 iterations.
  const auto sm = gs::test::json::parse(sec["summary/root"]);
  CHECK_NEAR(sm["ev"][0].num + sm["ev"][1].num, 100.0, 1e-3);
  // MES in the same pot-share convention: MES >= EV per seat, and exploitability = Σ_s (MES − EV) / 2, the
  // general (raked or not) form of nodeview.md §5; it equals (Σ MES − pot) / 2 only without rake.
  CHECK(sm["mes"][0].num >= sm["ev"][0].num - 1e-6);
  CHECK(sm["mes"][1].num >= sm["ev"][1].num - 1e-6);
  CHECK_NEAR(((sm["mes"][0].num - sm["ev"][0].num) + (sm["mes"][1].num - sm["ev"][1].num)) / 2,
             sm["exploitability_chips"].num, 1e-5);
  CHECK(sm["exploitability_pct"].num < 1.0);
  CHECK_EQ(int(sm["iteration"].num), gsol::kGoldenIterations);
}

TEST(api_gsol_rejects_corrupt) {
  std::string file = read_file(kGolden);
  std::string bad = file;
  bad[0] = 'X';
  bool threw = false;
  try {
    gsol::parse(bad);
  } catch (const std::exception&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    gsol::parse(file.substr(0, 40));  // truncated header
  } catch (const std::exception&) {
    threw = true;
  }
  CHECK(threw);
}

TEST(api_gsol_quantize_u16) {
  // Ties go to the lower action index; the units always sum to 65535.
  uint16_t q[8];
  const float half[3] = {0.5f, 0.5f, 0.f};
  gsol::quantize_u16(half, 1, 3, q);
  CHECK_EQ(q[0], uint16_t(32768));
  CHECK_EQ(q[1], uint16_t(32767));
  CHECK_EQ(q[2], uint16_t(0));
  // k up to 8: every action (the last included) within one unit of p_a / Σp.
  uint64_t x = 0x9E3779B97F4A7C15ull;
  double worst = 0;
  for (int trial = 0; trial < 20000; ++trial) {
    const int k = 2 + trial % 7;
    float p[8];
    double sum = 0;
    for (int a = 0; a < k; ++a) {
      x ^= x << 13, x ^= x >> 7, x ^= x << 17;
      p[a] = (trial % 3 == 0 && a % 2) ? 0.f : float(double(x >> 11) / 9007199254740992.0);
      sum += p[a];
    }
    if (sum == 0) continue;
    gsol::quantize_u16(p, 1, k, q);
    uint32_t tot = 0;
    for (int a = 0; a < k; ++a) {
      tot += q[a];
      worst = std::max(worst, std::fabs(q[a] / 65535.0 - p[a] / sum));
    }
    CHECK_EQ(tot, 65535u);
  }
  CHECK(worst <= 1.0 / 65535 + 1e-12);
}
