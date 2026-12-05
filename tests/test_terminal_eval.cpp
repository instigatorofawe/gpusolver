#include <algorithm>
#include <cmath>
#include <random>

#include "gpusolver/terminal_eval.hpp"
#include "test_framework.hpp"

namespace {

std::vector<gs::Hole> all_combos() {
  std::vector<gs::Hole> v;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b) v.push_back({gs::Card(b), gs::Card(a)});
  return v;
}

std::vector<gs::Hole> random_range(std::mt19937& rng, int n) {
  auto v = all_combos();
  std::shuffle(v.begin(), v.end(), rng);
  v.resize(n);
  return v;
}

std::array<gs::Card, 5> random_board(std::mt19937& rng) {
  std::array<gs::Card, 52> deck;
  for (int i = 0; i < 52; ++i) deck[i] = gs::Card(i);
  std::shuffle(deck.begin(), deck.end(), rng);
  return {deck[0], deck[1], deck[2], deck[3], deck[4]};
}

std::vector<float> random_reach(std::mt19937& rng, int n) {
  std::uniform_real_distribution<float> u(0.f, 1.f);
  std::vector<float> r(n);
  for (auto& x : r) x = u(rng) < 0.15f ? 0.f : u(rng);
  return r;
}

// Max abs error relative to the opponent's total reach (the natural scale of the values).
double rel_err(const std::vector<float>& a, const std::vector<float>& b, const std::vector<float>& reach) {
  double scale = 0, err = 0;
  for (float x : reach) scale += x;
  for (size_t i = 0; i < a.size(); ++i) err = std::max(err, double(std::fabs(a[i] - b[i])));
  return err / std::max(scale, 1e-12);
}

void check_all_kernels(const gs::RiverTerminalIndex& ix, std::mt19937& rng) {
  const int nt = ix.n_trav(), no = ix.n_opp();
  for (int b = 0; b < ix.n_boards(); ++b) {
    std::vector<std::vector<float>> reach(8);
    for (auto& r : reach) r = random_reach(rng, no);
    const float pay[8] = {1.f, -2.f, 0.5f, 3.f, 1.f, 1.f, -1.f, 0.25f};
    std::vector<float> ref(nt), got(nt);
    std::vector<std::vector<float>> outs(8, std::vector<float>(nt));
    const float* rp[8];
    float* op[8];
    for (int w = 0; w < 8; ++w) {
      rp[w] = reach[w].data();
      op[w] = outs[w].data();
    }

    // Showdown
    gs::showdown_naive(ix, b, rp[0], pay[0], ref.data());
    gs::showdown_sweep_f64(ix, b, rp[0], pay[0], got.data());
    CHECK(rel_err(ref, got, reach[0]) < 1e-6);
    gs::showdown_scan<1>(ix, b, rp, pay, op);
    CHECK(rel_err(ref, outs[0], reach[0]) < 1e-5);
    for (int W : {4, 8}) {
      if (W == 4) gs::showdown_scan<4>(ix, b, rp, pay, op);
      else gs::showdown_scan<8>(ix, b, rp, pay, op);
      for (int w = 0; w < W; ++w) {
        gs::showdown_naive(ix, b, rp[w], pay[w], ref.data());
        CHECK(rel_err(ref, outs[w], reach[w]) < 1e-5 * std::fabs(pay[w]) + 1e-12);
      }
    }

    // Fold
    gs::fold_naive(ix, b, rp[0], pay[0], ref.data());
    gs::fold_bins_f64(ix, b, rp[0], pay[0], got.data());
    CHECK(rel_err(ref, got, reach[0]) < 1e-6);
    gs::fold_scan<1>(ix, b, rp, pay, op);
    CHECK(rel_err(ref, outs[0], reach[0]) < 1e-5);
    gs::fold_scan<8>(ix, b, rp, pay, op);
    for (int w = 0; w < 8; ++w) {
      gs::fold_naive(ix, b, rp[w], pay[w], ref.data());
      CHECK(rel_err(ref, outs[w], reach[w]) < 1e-5 * std::fabs(pay[w]) + 1e-12);
    }
  }
}

}  // namespace

TEST(terminal_eval_random_ranges_match_naive) {
  std::mt19937 rng(7);
  for (int trial = 0; trial < 4; ++trial) {
    std::vector<std::array<gs::Card, 5>> boards;
    for (int b = 0; b < 6; ++b) boards.push_back(random_board(rng));
    gs::RiverTerminalIndex ix(random_range(rng, 150 + 100 * trial), random_range(rng, 300 - 50 * trial), boards);
    check_all_kernels(ix, rng);
  }
}

TEST(terminal_eval_overlapping_ranges_and_ties) {
  // Identical ranges (same-hand correction matters for fold) and boards where the board plays
  // (royal flush on board -> every showdown is a tie -> showdown values are exactly 0).
  std::mt19937 rng(11);
  auto range = random_range(rng, 400);
  using gs::make_card;
  std::vector<std::array<gs::Card, 5>> boards = {
      {make_card(12, 3), make_card(11, 3), make_card(10, 3), make_card(9, 3), make_card(8, 3)},  // AsKsQsJsTs
      {make_card(5, 0), make_card(5, 1), make_card(5, 2), make_card(0, 0), make_card(0, 1)},     // 777 22
      random_board(rng)};
  gs::RiverTerminalIndex ix(range, range, boards);
  check_all_kernels(ix, rng);

  auto reach = random_reach(rng, ix.n_opp());
  std::vector<float> out(ix.n_trav());
  gs::showdown_sweep_f64(ix, 0, reach.data(), 1.f, out.data());
  CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == 0.f; }));
}
