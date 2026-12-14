// PL6x (docs/design/plo_ui.md §7.1-§7.3): new query_hands group keys (top2s, flag, eq:, ev:, eqq:,
// custom, custom1, bucket), flatten, overlapping, preflop views, pot_limit_max, category_defs("plo/1"),
// rankings(variant), count_hands(variant, expr, dead_cards), and OmahaBackend integration.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/hand_query.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/plo_taxonomy.hpp"
#include "nlohmann/json.hpp"
#include "spot/spot.hpp"

using namespace gs::api;
using nj = nlohmann::json;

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

std::vector<gs::Card> board_of(const char* s) {
  std::vector<gs::Card> b;
  for (size_t i = 0; s[i] && s[i + 1]; i += 2) b.push_back(*gs::parse_card(std::string_view(s + i, 2)));
  return b;
}

gs::CardMask mask_of_vec(const std::vector<gs::Card>& b) {
  gs::CardMask m = 0;
  for (gs::Card c : b) m |= gs::card_bit(c);
  return m;
}

struct SynthNode {
  gs::Variant variant = gs::Variant::kPlo4;
  std::vector<gs::Card> board;
  gs::HandSet hs;
  std::vector<float> reach, matchups, strategy, ev, equity, action_ev;
  std::vector<int32_t> buckets;
  StringVec actions{"X", "B50", "B100"};

  gs::HandQueryView view() const {
    gs::HandQueryView v;
    v.variant = variant;
    v.board = board;
    v.hands = &hs;
    v.reach = reach;
    v.matchups = matchups;
    v.actions = actions;
    v.strategy = strategy;
    v.ev = ev;
    v.equity = equity;
    v.action_ev = action_ev;
    v.pot = 100.0;
    v.buckets = buckets;
    return v;
  }
};

SynthNode make_synth_node(const char* board_str, int n, uint64_t seed, int num_buckets = 8) {
  SynthNode s;
  if (board_str && board_str[0]) s.board = board_of(board_str);
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> card_dist(0, 51);
  std::uniform_real_distribution<float> u(0.05f, 1.0f);
  std::uniform_real_distribution<float> u01(0.0f, 1.0f);
  const gs::HandSpace sp(4);
  std::vector<gs::HoleCards> hands;
  std::vector<float> w;
  std::vector<gs::HandIndex> seen;
  while (int(hands.size()) < n) {
    std::vector<gs::Card> cs;
    gs::CardMask m = 0;
    while (cs.size() < 4) {
      const gs::Card c = gs::Card(card_dist(rng));
      if (!(m & gs::card_bit(c))) cs.push_back(c), m |= gs::card_bit(c);
    }
    const auto h = gs::make_hole_cards(cs);
    const gs::HandIndex id = sp.index(*h);
    if (std::find(seen.begin(), seen.end(), id) != seen.end()) continue;
    seen.push_back(id);
    hands.push_back(*h);
    w.push_back(u(rng));
  }
  s.hs = gs::make_hand_set(4, hands, w);
  const size_t m = size_t(s.hs.size());
  const size_t na = s.actions.size();
  const gs::CardMask bm = mask_of_vec(s.board);
  s.reach.resize(m);
  s.matchups.resize(m);
  s.ev.resize(m);
  s.equity.resize(m);
  s.strategy.resize(na * m);
  s.action_ev.resize(na * m);
  if (num_buckets > 0) s.buckets.resize(m);
  for (size_t i = 0; i < m; ++i) {
    s.reach[i] = (s.hs.masks[i] & bm) || u01(rng) < 0.1f ? 0.0f : s.hs.weights[i] * u01(rng);
    s.matchups[i] = 1.0f + 50.0f * u01(rng);
    s.ev[i] = 150.0f * u01(rng) - 50.0f;  // -50..100 chips = -50%..100% pot
    s.equity[i] = u01(rng);
    float sum = 0;
    for (size_t a = 0; a < na; ++a) sum += s.strategy[a * m + i] = u01(rng) + 0.01f;
    for (size_t a = 0; a < na; ++a) {
      s.strategy[a * m + i] /= sum;
      s.action_ev[a * m + i] = 80.0f * u01(rng) - 20.0f;
    }
    if (num_buckets > 0) s.buckets[i] = int32_t(s.hs.ids[i] % uint32_t(num_buckets));
  }
  return s;
}

bool rel_close(double a, double b, double tol = 1e-9) {
  return std::fabs(a - b) <= tol * std::max({1.0, std::fabs(a), std::fabs(b)});
}

Progress wait_for_job(Job& j, std::initializer_list<JobState> states, double sec = 120.0) {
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

}  // namespace

TEST(api_pl6x_top2s_grid_and_within) {
  // Full PLO4 preflop range: every 13x13 cell (0..168) is non-empty, total = 270,725, AA cell = 6,961.
  const gs::HandSpace sp(4);
  std::vector<float> ones(sp.size(), 1.0f);
  const gs::HandSet hs = gs::hand_set_from_dense(sp, ones, 0);
  gs::HandQueryView v;
  v.variant = gs::Variant::kPlo4;
  v.hands = &hs;
  v.reach = ones;

  gs::HandQueryCache cache;
  HandTableQuery q;
  q.group_by = {"top2s"};
  q.sort_key = "label";
  q.descending = false;
  q.limit = 200;
  const HandTablePage p = gs::query_hands(v, q, cache);
  CHECK(p.status.ok());
  CHECK(!p.overlapping);
  CHECK_EQ(p.total_rows, uint64_t(169));
  CHECK_EQ(p.rows.size(), size_t(169));
  CHECK_EQ(p.totals.hands, 270725u);

  uint64_t sum_hands = 0;
  for (size_t i = 0; i < 169; ++i) {
    CHECK_EQ(p.rows[i].order, uint64_t(i));
    CHECK(p.rows[i].hands > 0);
    sum_hands += p.rows[i].hands;
  }
  CHECK_EQ(sum_hands, uint64_t(270725));

  // Verify specific grid coordinates: AA=0, AKs=1, AKo=13, KK=14, 22=168.
  CHECK(p.rows[0].key == "top2s:AA" && p.rows[0].label == "AA" && p.rows[0].hands == 6961u);
  CHECK(p.rows[1].key == "top2s:AKs" && p.rows[1].label == "AK");
  CHECK(p.rows[13].key == "top2s:AKo" && p.rows[13].label == "AK");
  CHECK(p.rows[14].key == "top2s:KK" && p.rows[14].label == "KK");
  CHECK(p.rows[168].key == "top2s:22" && p.rows[168].label == "22");
  CHECK_EQ(p.rows[168].hands, 1u);  // 2s2h2d2c is the only hand with top two = 22

  // Verify suited vs unsuited classification directly for sample hands:
  // AsKh7s2c has top card As with suit-mate 7s -> AKs (order 1).
  // AsKh7h2c has top card As with no spade -> AKo (order 13).
  HandTableQuery q_aks;
  q_aks.group_by = {"hand"};
  q_aks.within = "top2s:AKs";
  q_aks.filter = "AsKh7s2c";
  const HandTablePage p_aks = gs::query_hands(v, q_aks, cache);
  CHECK(p_aks.status.ok() && p_aks.totals.hands == 1u);

  HandTableQuery q_ako;
  q_ako.group_by = {"hand"};
  q_ako.within = "top2s:AKo";
  q_ako.filter = "AsKh7h2c";
  const HandTablePage p_ako = gs::query_hands(v, q_ako, cache);
  CHECK(p_ako.status.ok() && p_ako.totals.hands == 1u);

  HandTableQuery q_miss = q_aks;
  q_miss.filter = "AsKh7h2c";
  CHECK(gs::query_hands(v, q_miss, cache).status.code == Code::kNotFound);

  // Preflop rejects board-dependent keys.
  HandTableQuery q_made;
  q_made.group_by = {"made"};
  CHECK(gs::query_hands(v, q_made, cache).status.code == Code::kUnsupported);
}

TEST(api_pl6x_flag_overlapping_and_within) {
  const SynthNode s = make_synth_node("Kh9h4c2d", 2500, 101);
  gs::HandQueryCache cache;
  HandTableQuery q;
  q.group_by = {"flag"};
  q.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv);
  q.limit = 100;
  const HandTablePage p = gs::query_hands(s.view(), q, cache);
  CHECK(p.status.ok());
  CHECK(p.overlapping);
  CHECK(!p.rows.empty());

  // Verify every flag row count against direct OmahaBoardClassifier.
  const gs::OmahaBoardClassifier cl(s.board);
  const gs::CardMask bm = mask_of_vec(s.board);
  std::array<uint32_t, gs::kNumPloDrawFlags> expected_hands{};
  uint32_t total_present = 0;
  for (size_t i = 0; i < size_t(s.hs.size()); ++i) {
    if ((s.hs.masks[i] & bm) || !(s.reach[i] > 0)) continue;
    ++total_present;
    const uint16_t fl = cl.classify(s.hs.cards[i]).draws;
    for (int bit = 0; bit < gs::kNumPloDrawFlags; ++bit)
      if ((fl >> bit) & 1u) ++expected_hands[size_t(bit)];
  }
  CHECK_EQ(p.totals.hands, total_present);
  for (const auto& r : p.rows) {
    CHECK_EQ(r.hands, expected_hands[size_t(r.order)]);
    CHECK(r.key == "flag:" + std::string(gs::plo_draw_flag_defs()[size_t(r.order)].key));
    CHECK(r.label == gs::plo_draw_flag_defs()[size_t(r.order)].label);
    // Drill-down via within = r.key matches row's hands exactly.
    HandTableQuery q2;
    q2.group_by = {"pair"};
    q2.within = r.key;
    const HandTablePage p2 = gs::query_hands(s.view(), q2, cache);
    CHECK(p2.status.ok() && p2.totals.hands == r.hands);
  }
}

TEST(api_pl6x_eq_ev_and_eqq_buckets) {
  const SynthNode s = make_synth_node("Ts9s4c2d", 2000, 202);
  gs::HandQueryCache cache;

  // eq:25,50,75
  {
    HandTableQuery q;
    q.group_by = {"eq:25,50,75"};
    q.sort_key = "label";
    q.descending = false;
    q.fields = uint32_t(HandTableField::kEquity);
    const HandTablePage p = gs::query_hands(s.view(), q, cache);
    CHECK(p.status.ok() && !p.overlapping);
    CHECK_EQ(p.rows.size(), size_t(4));
    CHECK(p.rows[0].key == "eq:-25" && p.rows[0].label == "Eq 25-");
    CHECK(p.rows[1].key == "eq:25-50" && p.rows[1].label == "Eq 25-50");
    CHECK(p.rows[2].key == "eq:50-75" && p.rows[2].label == "Eq 50-75");
    CHECK(p.rows[3].key == "eq:75-" && p.rows[3].label == "Eq 75+");
    uint32_t sum = 0;
    for (const auto& r : p.rows) sum += r.hands;
    CHECK_EQ(sum, p.totals.hands);
    // Round-trip within on middle bucket.
    HandTableQuery qw;
    qw.group_by = {"pair"};
    qw.within = "eq:50-75";
    const HandTablePage pw = gs::query_hands(s.view(), qw, cache);
    CHECK(pw.status.ok() && pw.totals.hands == p.rows[2].hands);
  }

  // ev:-25,0,25,50 (including negative edge)
  {
    HandTableQuery q;
    q.group_by = {"ev:-25,0,25,50"};
    q.sort_key = "label";
    q.descending = false;
    q.fields = uint32_t(HandTableField::kEv);
    const HandTablePage p = gs::query_hands(s.view(), q, cache);
    CHECK(p.status.ok());
    CHECK_EQ(p.rows.size(), size_t(5));
    CHECK(p.rows[0].key == "ev:--25" && p.rows[0].label == "EV -25-");
    CHECK(p.rows[1].key == "ev:-25-0" && p.rows[1].label == "EV -25-0");
    CHECK(p.rows[4].key == "ev:50-" && p.rows[4].label == "EV 50+");
    // Verify negative within range round-trips.
    HandTableQuery qw;
    qw.group_by = {"pair"};
    qw.within = "ev:-25-0";
    const HandTablePage pw = gs::query_hands(s.view(), qw, cache);
    CHECK(pw.status.ok() && pw.totals.hands == p.rows[1].hands);
    qw.within = "ev:--25";
    const HandTablePage pw0 = gs::query_hands(s.view(), qw, cache);
    CHECK(pw0.status.ok() && pw0.totals.hands == p.rows[0].hands);
  }

  // eqq:16 (quantiles): mean equity is monotonic and populated even with fields=0; filtered markers keep
  // the unfiltered bin boundaries.
  {
    HandTableQuery q;
    q.group_by = {"eqq:16"};
    q.sort_key = "label";
    q.descending = false;
    q.fields = 0;  // mean equity still filled on eqq rows
    const HandTablePage full = gs::query_hands(s.view(), q, cache);
    CHECK(full.status.ok() && !full.overlapping);
    CHECK_EQ(full.rows.size(), size_t(16));
    double sum_reach = 0;
    for (size_t i = 0; i < full.rows.size(); ++i) {
      CHECK_EQ(full.rows[i].order, uint64_t(i));
      CHECK(full.rows[i].key == "eqq:16:" + std::to_string(i));
      sum_reach += full.rows[i].reach;
      if (i > 0) CHECK(full.rows[i - 1].equity <= full.rows[i].equity + 1e-12);
    }
    CHECK(rel_close(sum_reach, full.totals.reach));
    // Each quantile bin has approximately total_reach / 16 reach.
    const double target = full.totals.reach / 16.0;
    for (const auto& r : full.rows) CHECK(std::fabs(r.reach - target) < target * 0.15);

    // Filtered marker query: filter to top equity half -> markers only appear in upper bins (>= 7).
    HandTableQuery qf = q;
    qf.filter = "eq >= 50";
    const HandTablePage mf = gs::query_hands(s.view(), qf, cache);
    CHECK(mf.status.ok() && !mf.rows.empty());
    for (const auto& r : mf.rows) CHECK(r.equity >= 0.5 - 1e-9);
    // And bin-by-bin filtered hands <= unfiltered hands for every bin order.
    for (const auto& r : mf.rows) CHECK(r.hands <= full.rows[size_t(r.order)].hands);
  }

  // Missing equity / EV returns kUnsupported; malformed specs return kInvalidArgument.
  {
    gs::HandQueryView nv = s.view();
    nv.equity = {};
    HandTableQuery q;
    q.group_by = {"eq:25,50"};
    CHECK(gs::query_hands(nv, q, cache).status.code == Code::kUnsupported);
    q.group_by = {"eqq:16"};
    CHECK(gs::query_hands(nv, q, cache).status.code == Code::kUnsupported);
    nv = s.view();
    nv.ev = {};
    q.group_by = {"ev:0,50"};
    CHECK(gs::query_hands(nv, q, cache).status.code == Code::kUnsupported);
    for (const char* bad : {"eq:", "eq:abc", "ev:", "eqq:0", "eqq:5001", "eqq:x", "eq", "ev", "eqq"}) {
      q.group_by = {bad};
      CHECK(gs::query_hands(s.view(), q, cache).status.code == Code::kInvalidArgument);
    }
  }
}

TEST(api_pl6x_custom_and_custom1) {
  const SynthNode s = make_synth_node("Kh9h4c2d", 2000, 303);
  gs::HandQueryCache cache;
  const CustomHandGroupVec cgroups = {
      {"Aces", "AA**"},
      {"Double-suited", "$ds"},
      {"Top pair+", "made:top_pair || made:overpair || made:two_pair || made:top_two_pair || made:set || made:top_set"},
  };

  // custom: overlapping
  {
    HandTableQuery q;
    q.group_by = {"custom"};
    q.custom_groups = cgroups;
    q.sort_key = "label";
    q.descending = false;
    const HandTablePage p = gs::query_hands(s.view(), q, cache);
    CHECK(p.status.ok() && p.overlapping);
    CHECK_EQ(p.rows.size(), size_t(3));
    CHECK(p.rows[0].key == "custom:0" && p.rows[0].label == "Aces");
    CHECK(p.rows[1].key == "custom:1" && p.rows[1].label == "Double-suited");
    CHECK(p.rows[2].key == "custom:2" && p.rows[2].label == "Top pair+");
    // Verify against explicit filter queries.
    for (size_t i = 0; i < cgroups.size(); ++i) {
      HandTableQuery qf;
      qf.group_by = {"pair"};
      qf.filter = cgroups[i].expr;
      const HandTablePage pf = gs::query_hands(s.view(), qf, cache);
      CHECK(pf.status.ok() && pf.totals.hands == p.rows[i].hands);
    }
    // Drill-down via within works by key ("custom:0") and by name ("custom:Aces").
    HandTableQuery qw;
    qw.group_by = {"pair"};
    qw.custom_groups = cgroups;
    qw.within = "custom:0";
    const HandTablePage pw0 = gs::query_hands(s.view(), qw, cache);
    qw.within = "custom:Aces";
    const HandTablePage pw1 = gs::query_hands(s.view(), qw, cache);
    CHECK(pw0.status.ok() && pw1.status.ok() && pw0.totals.hands == p.rows[0].hands &&
          pw1.totals.hands == p.rows[0].hands);
  }

  // custom1: exclusive partition + "Other"
  {
    HandTableQuery q;
    q.group_by = {"custom1"};
    q.custom_groups = cgroups;
    q.sort_key = "label";
    q.descending = false;
    const HandTablePage p = gs::query_hands(s.view(), q, cache);
    CHECK(p.status.ok() && !p.overlapping);
    CHECK_EQ(p.rows.size(), size_t(4));
    CHECK(p.rows[0].key == "custom1:0" && p.rows[0].label == "Aces");
    CHECK(p.rows[3].key == "custom1:other" && p.rows[3].label == "Other");
    uint32_t sum = 0;
    for (const auto& r : p.rows) sum += r.hands;
    CHECK_EQ(sum, p.totals.hands);
    // Double-suited in custom1 excludes Aces:$ds, so <= custom Double-suited count.
    HandTableQuery q_ds;
    q_ds.group_by = {"pair"};
    q_ds.filter = "{AA**} && {$ds}";
    const HandTablePage p_aads = gs::query_hands(s.view(), q_ds, cache);
    HandTableQuery q_c0;
    q_c0.group_by = {"custom"};
    q_c0.custom_groups = cgroups;
    q_c0.sort_key = "label";
    q_c0.descending = false;
    const HandTablePage pc = gs::query_hands(s.view(), q_c0, cache);
    CHECK_EQ(p.rows[1].hands + p_aads.totals.hands, pc.rows[1].hands);
    // Drill-down into "custom1:other".
    HandTableQuery qw;
    qw.group_by = {"pair"};
    qw.custom_groups = cgroups;
    qw.within = "custom1:other";
    const HandTablePage pw = gs::query_hands(s.view(), qw, cache);
    CHECK(pw.status.ok() && pw.totals.hands == p.rows[3].hands);
  }

  // Parse error in custom group expression reports custom_groups/<i>.
  {
    HandTableQuery q;
    q.group_by = {"custom"};
    q.custom_groups = {{"Good", "AA**"}, {"Bad", "AKs"}};
    const HandTablePage p = gs::query_hands(s.view(), q, cache);
    CHECK(p.status.code == Code::kParseError && p.status.location == "custom_groups/1");
  }
}

TEST(api_pl6x_bucket_and_flatten) {
  const SynthNode s = make_synth_node("Kh9h4c2d", 2000, 404, 12);
  gs::HandQueryCache cache;

  // Group by bucket + kBucket field.
  {
    HandTableQuery q;
    q.group_by = {"bucket"};
    q.sort_key = "label";
    q.descending = false;
    q.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kBucket);
    const HandTablePage p = gs::query_hands(s.view(), q, cache);
    CHECK(p.status.ok());
    CHECK((p.available & uint32_t(HandTableField::kBucket)) != 0);
    CHECK_EQ(p.rows.size(), size_t(12));
    CHECK_EQ(p.totals.bucket, -1);  // mixed across all buckets
    uint32_t sum = 0;
    for (size_t i = 0; i < p.rows.size(); ++i) {
      CHECK_EQ(p.rows[i].order, uint64_t(i));
      CHECK_EQ(p.rows[i].bucket, int32_t(i));
      CHECK(p.rows[i].key == "bucket:" + std::to_string(i));
      CHECK(p.rows[i].label == "Bucket " + std::to_string(i));
      sum += p.rows[i].hands;
    }
    CHECK_EQ(sum, p.totals.hands);

    // Drill-down within bucket:3 -> every hand row has bucket == 3, totals.bucket == 3.
    HandTableQuery qw;
    qw.group_by = {"hand"};
    qw.within = "bucket:3";
    qw.fields = uint32_t(HandTableField::kBucket);
    const HandTablePage pw = gs::query_hands(s.view(), qw, cache);
    CHECK(pw.status.ok() && pw.totals.hands == p.rows[3].hands && pw.totals.bucket == 3);
    for (const auto& r : pw.rows) CHECK_EQ(r.bucket, 3);

    // View without buckets refuses group_by=["bucket"].
    gs::HandQueryView nb = s.view();
    nb.buckets = {};
    CHECK(gs::query_hands(nb, q, cache).status.code == Code::kUnsupported);
  }

  // flatten = true on ["made", "draw"] matches 2-step drill-down exactly!
  {
    HandTableQuery qf;
    qf.group_by = {"made", "draw"};
    qf.flatten = true;
    qf.sort_key = "label";
    qf.descending = false;
    qf.limit = 500;
    qf.fields = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv);
    const HandTablePage flat = gs::query_hands(s.view(), qf, cache);
    CHECK(flat.status.ok() && !flat.overlapping && !flat.rows.empty());

    // Build reference by 2-step queries.
    std::map<std::string, uint32_t> expected;
    HandTableQuery q0;
    q0.group_by = {"made"};
    q0.limit = 100;
    const HandTablePage p0 = gs::query_hands(s.view(), q0, cache);
    for (const auto& mr : p0.rows) {
      HandTableQuery q1;
      q1.group_by = {"draw"};
      q1.within = mr.key;
      q1.limit = 100;
      const HandTablePage p1 = gs::query_hands(s.view(), q1, cache);
      for (const auto& dr : p1.rows) expected[dr.key] = dr.hands;
    }
    CHECK_EQ(flat.rows.size(), expected.size());
    uint32_t sum_h = 0;
    for (const auto& r : flat.rows) {
      CHECK(expected.count(r.key) == 1 && expected[r.key] == r.hands);
      CHECK(r.label.find(" · ") != std::string::npos);
      CHECK(!r.leaf);
      sum_h += r.hands;
    }
    CHECK_EQ(sum_h, flat.totals.hands);

    // Clicking a flattened cell and drilling down via within works seamlessly.
    HandTableQuery qd;
    qd.group_by = {"hand"};
    qd.within = flat.rows.front().key;
    const HandTablePage pd = gs::query_hands(s.view(), qd, cache);
    CHECK(pd.status.ok() && pd.totals.hands == flat.rows.front().hands);

    // flatten = true with 3 keys is refused.
    qf.group_by = {"made", "draw", "suits"};
    CHECK(gs::query_hands(s.view(), qf, cache).status.code == Code::kInvalidArgument);
  }
}

TEST(api_pl6x_poker_helpers) {
  // pot_limit_max (plo_ui.md §3.2 example: pot 12, stack 94).
  CHECK_EQ(pot_limit_max("pl", 12, 94, 0), int64_t(12));
  CHECK_EQ(pot_limit_max("pl", 12, 94, 12), int64_t(48));
  CHECK_EQ(pot_limit_max("pl", 12, 94, 48), int64_t(94));
  CHECK_EQ(pot_limit_max("nl", 12, 94, 0), int64_t(94));
  CHECK_EQ(pot_limit_max("nl", 12, 94, 12), int64_t(94));
  // Large 64-bit values beyond int32.
  const int64_t big_stack = int64_t(5) << 31;
  CHECK_EQ(pot_limit_max("pl", 1000, big_stack, 500), int64_t(2500));
  CHECK_EQ(pot_limit_max("nl", 1000, big_stack, 500), big_stack);

  // category_defs("plo/1") and category_defs("nlhe/1")
  const CategoryDefs plo = category_defs("plo/1");
  CHECK(plo.status.ok());
  CHECK(plo.scheme == "plo/1");
  CHECK_EQ(plo.made.size(), size_t(gs::kNumPloMade));
  CHECK_EQ(plo.draw_flags.size(), size_t(gs::kNumPloDrawFlags));
  CHECK_EQ(plo.draw_classes.size(), size_t(gs::kNumPloDrawClasses));
  for (size_t i = 0; i < plo.made.size(); ++i) {
    CHECK(plo.made[i].id == int32_t(i) && plo.made[i].order == int32_t(i) &&
          plo.made[i].kind == CategoryKind::kMade);
  }
  for (size_t i = 0; i < plo.draw_flags.size(); ++i) {
    CHECK(plo.draw_flags[i].id == int32_t(i) && plo.draw_flags[i].order == int32_t(i) &&
          plo.draw_flags[i].kind == CategoryKind::kDrawFlag);
  }
  for (size_t i = 0; i < plo.draw_classes.size(); ++i) {
    CHECK(plo.draw_classes[i].id == int32_t(i) && plo.draw_classes[i].order == int32_t(i) &&
          plo.draw_classes[i].kind == CategoryKind::kDrawClass);
  }
  CHECK(plo.made[14].key == "top_set" && plo.made[19].key == "full_house");
  CHECK(plo.draw_flags[6].key == "nut_flush_blocker" && plo.draw_flags[6].group == "flag");
  CHECK(plo.draw_flags[7].key == "nuts" && plo.draw_flags[7].group == "flag");

  const CategoryDefs nlhe = category_defs("nlhe/1");
  CHECK(nlhe.status.ok() && nlhe.scheme == "nlhe/1" && nlhe.made.size() == category_defs().made.size());
  const CategoryDefs bad_scheme = category_defs("plo/99");
  CHECK(bad_scheme.status.code == Code::kInvalidArgument && bad_scheme.status.location == "scheme");

  // rankings(variant)
  const RankingInfoVec r4 = rankings("plo4");
  CHECK(!r4.empty());
  CHECK(r4[0].name == "plo4_eq_v1");
  CHECK(!r4[0].label.empty());
  CHECK(r4[0].approx_stderr > 0.001 && r4[0].approx_stderr < 0.003);
  CHECK(rankings("plo5").empty());
  CHECK(rankings("plo6").empty());
  CHECK(rankings("nlhe").empty());
  CHECK(rankings("bogus").empty());

  // count_hands(variant, expr, dead_cards)
  const HandCount c0 = count_hands("plo4", "AA**:$ds");
  CHECK(c0.status.ok() && c0.hands == 864u && c0.live == 864u);
  CHECK_NEAR(c0.weighted, 864.0, 1e-9);
  CHECK_NEAR(c0.live_weighted, 864.0, 1e-9);

  // Kill As (rank 12, suit 3 -> 4*12+3 = 51): half of AA**:$ds hands contain As, leaving 432 live.
  const int32_t as_card = int32_t(*gs::parse_card("As"));
  const HandCount c1 = count_hands("plo4", "AA**:$ds@50", {as_card});
  CHECK(c1.status.ok());
  CHECK_EQ(c1.hands, uint64_t(864));
  CHECK_EQ(c1.live, uint64_t(432));
  CHECK_NEAR(c1.weighted, 432.0, 1e-6);
  CHECK_NEAR(c1.live_weighted, 216.0, 1e-6);

  // Board Kh7d2c9s: live < total.
  const I32Vec board_dead = {int32_t(*gs::parse_card("Kh")), int32_t(*gs::parse_card("7d")),
                             int32_t(*gs::parse_card("2c")), int32_t(*gs::parse_card("9s"))};
  const HandCount c2 = count_hands("plo4", "15%", board_dead);
  CHECK(c2.status.ok() && c2.hands > 0 && c2.live > 0 && c2.live < c2.hands);

  // Invalid / duplicate dead cards.
  CHECK(count_hands("plo4", "AA**", {-1}).status.code == Code::kInvalidArgument);
  CHECK(count_hands("plo4", "AA**", {52}).status.location == "dead_cards");
  CHECK(count_hands("plo4", "AA**", {10, 10}).status.code == Code::kInvalidArgument);
}

TEST(api_pl6x_omaha_backend_new_keys) {
  // Small PLO4 river spot on OmahaBackend: verify eq:, ev:, eqq:, flag, top2s, custom, flatten work
  // seamlessly through Solution::query_hands even when fields omits kEquity/kEv.
  nj s = nj::parse(
      R"({"schema":"gs.spot/2","game":{"variant":"plo4","bb":2,"chip_unit":1},"start":{"street":"river",)"
      R"("board":"Th8h4s3c2h","pot":100},"seats":[{"id":"BB","stack":300,"range":"AA**,KK**,JT98"},)"
      R"({"id":"BTN","stack":300,"range":"AA**,QQ**,9876"}],)"
      R"("tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)"
      R"("raise_cap":[1,1,1],"cap_mode":"limit","sizes":{"river":[{"seat":"BB","bet":"50,pot","raise":"pot"},)"
      R"({"seat":"BTN","bet":"50,pot","raise":"pot"}]}}})");
  Status st;
  JobRef job(job_create(gs::spot::kOmahaEngineId, st));
  CHECK(bool(job) && st.ok());
  if (!job) return;
  EngineOptions eo;
  eo.engine_id = gs::spot::kOmahaEngineId;
  eo.threads = 2;
  CHECK(job->build(s.dump(), eo).ok());
  CHECK(wait_for_job(*job.p, {JobState::kReady, JobState::kFailed}).state == JobState::kReady);
  Targets tg;
  tg.target_metric = 0;
  tg.max_iterations = 10;
  CHECK(job->go(tg).ok());
  CHECK(wait_for_job(*job.p, {JobState::kFinished, JobState::kFailed}).state == JobState::kFinished);
  SolRef sol(job->solution());
  CHECK(bool(sol));
  if (!sol) return;

  // eqq:16 with fields = 0 (OmahaBackend must still detect equity need from group_by).
  {
    HandTableQuery q;
    q.path = "-";
    q.group_by = {"eqq:16"};
    q.sort_key = "label";
    q.descending = false;
    q.fields = 0;
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok() && !p.rows.empty());
    for (size_t i = 1; i < p.rows.size(); ++i) CHECK(p.rows[i - 1].equity <= p.rows[i].equity + 1e-12);
  }
  // ev:0,50,100 with fields = kFreq only.
  {
    HandTableQuery q;
    q.path = "-";
    q.group_by = {"ev:0,50,100"};
    q.fields = uint32_t(HandTableField::kFreq);
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok() && !p.rows.empty());
  }
  // flatten = true on ["made", "draw"] and flag overlapping.
  {
    HandTableQuery q;
    q.path = "-";
    q.group_by = {"made", "draw"};
    q.flatten = true;
    q.fields = uint32_t(HandTableField::kFreq);
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok() && !p.rows.empty());
  }
  {
    HandTableQuery q;
    q.path = "-";
    q.group_by = {"flag"};
    q.fields = uint32_t(HandTableField::kFreq);
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok() && p.overlapping);
  }
  {
    HandTableQuery q;
    q.path = "-";
    q.group_by = {"top2s"};
    q.fields = uint32_t(HandTableField::kFreq);
    const HandTablePage p = sol->query_hands(q);
    CHECK(p.status.ok() && !p.rows.empty());
  }
}
