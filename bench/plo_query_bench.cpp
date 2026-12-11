// PL6 query latency (docs/design/pl6.md §4 G5; plo.md §6.3's budget: one query on a PLO4 flop node <= 16 ms
// once the per-board caches are warm). A synthetic node over every live PLO4 hand of a flop (211,876 on a
// rainbow flop), deterministic values, 4 actions; cold and warm times per query shape, one thread.
//
//   plo_query_bench [--board Kh7d2c] [--hands N] [--reps R] [--smoke]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "gpusolver/hand_query.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/hand_space.hpp"

using namespace gs;

namespace {

double now_ms() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

uint32_t mix(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352dU;
  x ^= x >> 15;
  x *= 0x846ca68bU;
  x ^= x >> 16;
  return x;
}

}  // namespace

int main(int argc, char** argv) {
  std::string board_s = "Kh7d2c";
  int hands = 0, reps = 7;
  bool smoke = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--board" && i + 1 < argc)
      board_s = argv[++i];
    else if (a == "--hands" && i + 1 < argc)
      hands = std::atoi(argv[++i]);
    else if (a == "--reps" && i + 1 < argc)
      reps = std::max(1, std::atoi(argv[++i]));
    else if (a == "--smoke")
      smoke = true;
    else {
      std::fprintf(stderr, "usage: plo_query_bench [--board Kh7d2c] [--hands N] [--reps R] [--smoke]\n");
      return 2;
    }
  }
  if (smoke) hands = 5000, reps = 1;
  const auto bc = parse_cards(board_s);
  if (!bc || bc->size() < 3 || bc->size() > 5) {
    std::fprintf(stderr, "bad --board\n");
    return 2;
  }
  const std::vector<Card> board = *bc;
  CardMask bm = 0;
  for (Card c : board) bm |= card_bit(c);
  const HandSpace space(4);
  std::vector<float> dense(space.size(), 0.f);
  for (HandIndex i = 0; i < space.size(); ++i)
    if (hands <= 0 || mix(i) % space.size() < uint32_t(hands) * 1.28)
      dense[i] = 0.5f + float(mix(i + 7) % 100) / 200.f;
  const HandSet hs = hand_set_from_dense(space, dense, bm);
  const size_t n = size_t(hs.size()), na = 4;
  std::vector<float> reach(n), matchups(n), ev(n), equity(n), strategy(na * n), action_ev(na * n);
  for (size_t i = 0; i < n; ++i) {
    const uint32_t h = mix(hs.ids[i]);
    reach[i] = (h % 10 == 0) ? 0.f : hs.weights[i] * float(h % 1000) / 1000.f;
    matchups[i] = 100.f + float(h % 5000) / 10.f;
    ev[i] = float(mix(h) % 1200) / 10.f - 10.f;
    equity[i] = float(mix(h + 1) % 1000) / 1000.f;
    float sum = 0;
    for (size_t a = 0; a < na; ++a) sum += strategy[a * n + i] = float(mix(h + 2 + uint32_t(a)) % 100) + 1.f;
    for (size_t a = 0; a < na; ++a) {
      strategy[a * n + i] /= sum;
      action_ev[a * n + i] = float(mix(h + 9 + uint32_t(a)) % 1000) / 10.f;
    }
  }
  HandQueryView v;
  v.variant = Variant::kPlo4;
  v.board = board;
  v.hands = &hs;
  v.hands_key = 42;
  v.reach = reach;
  v.matchups = matchups;
  v.actions = {"X", "B33", "B66", "B100"};
  v.strategy = strategy;
  v.ev = ev;
  v.equity = equity;
  v.action_ev = action_ev;
  v.pot = 60;
  std::printf("plo_query_bench: board %s, %zu hands, %zu actions, %d reps (median)\n", board_s.c_str(), n, na,
              reps);

  HandQueryCache cache;
  bool ok = true;
  double worst_warm = 0;
  auto run = [&](const char* name, api::HandTableQuery q, bool gate) {
    q.fields = 31;
    const double t0 = now_ms();
    api::HandTablePage p = query_hands(v, q, cache);
    const double cold = now_ms() - t0;
    if (!p.status.ok()) {
      std::printf("  %-44s ERROR %s\n", name, p.status.message.c_str());
      ok = false;
      return p;
    }
    std::vector<double> t;
    for (int r = 0; r < reps; ++r) {
      const double a = now_ms();
      p = query_hands(v, q, cache);
      t.push_back(now_ms() - a);
    }
    std::sort(t.begin(), t.end());
    const double med = t[t.size() / 2];
    if (gate) worst_warm = std::max(worst_warm, med);
    std::printf("  %-44s first %8.2f ms   warm %7.3f ms (min %.3f, max %.3f)   rows %llu\n", name, cold, med,
                t.front(), t.back(), (unsigned long long)p.total_rows);
    return p;
  };
  api::HandTableQuery q;
  q.group_by = {"made"};
  const api::HandTablePage made = run("made (cold: classifies the board)", q, true);
  q.group_by = {"draw"};
  run("draw", q, true);
  if (!made.rows.empty()) {
    q.group_by = {"draw", "iso"};
    q.within = made.rows.front().key;
    run("draw within the largest made row", q, true);
    q.within.clear();
  }
  q.group_by = {"pair", "suits", "top2"};
  const api::HandTablePage pair = run("pair (cold: preflop facts)", q, true);
  if (!pair.rows.empty()) {
    q.group_by = {"top2"};
    q.within = pair.rows.front().key + "/suits:double_suited";
    run("top2 within pair / double-suited", q, true);
    q.within.clear();
  }
  q.group_by = {"iso"};
  run("iso, top 200 by reach", q, true);
  q.group_by = {};
  q.sort_key = "ev";
  run("hands, top 200 by EV", q, true);
  q.offset = 10000;
  run("hands by EV, page at offset 10,000 (full sort)", q, true);
  q.offset = 0;
  q.sort_key = "reach";
  q.group_by = {"iso_board"};
  run("iso_board (cold: board classes)", q, true);
  q.group_by = {"made"};
  q.filter = "RROO,AxKx**,$0g:$ds";
  run("made, heavy PL2 filter (cold: evaluates it)", q, true);
  // (The board is rainbow: a backdoor flush draw or a gutshot, so the filter selects hands.)
  q.filter = "made:top_pair && (backdoor_flush_draw || gutshot) && {$ds}";
  run("made, category + PL2 filter", q, true);
  q.filter = "eq >= 60 && {AA**,KK**}";
  run("made, equity + PL2 filter (re-evaluated)", q, true);
  q.filter.clear();
  q.group_by = {"made", "draw"};
  q.within = made.rows.empty() ? "" : made.rows.front().key + "/draw:no_draw";
  if (!q.within.empty()) {
    q.group_by = {"hand"};
    q.limit = 24;
    run("tiles: 24 hands within made / draw", q, true);
  }
  std::printf("cache: %zu entries, %.1f MB\n", cache.entries(), double(cache.bytes()) / (1 << 20));
  std::printf("G5 warm worst %.3f ms (gate 16 ms): %s\n", worst_warm,
              ok && worst_warm <= 16.0 ? "PASS" : "FAIL");
  if (smoke) return ok ? 0 : 1;
  return ok && worst_warm <= 16.0 ? 0 : 1;
}
