#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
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

// kind 0: showdown, 1: fold, 2: raked showdown (rake[w] = -pay[w] / 8). simd: vector width (0 = default).
template <int W>
void run_scan(int kind, const gs::RiverTerminalIndex& ix, int b, const float* const* rp, const float* pay,
              float* const* op, int simd) {
  float rake[16];
  for (int w = 0; w < 16; ++w) rake[w] = -pay[w] / 8;
  if (kind == 1) gs::fold_scan<W>(ix, b, rp, pay, op, simd);
  else if (kind == 2) gs::showdown_scan_raked<W>(ix, b, rp, pay, rake, op, simd);
  else gs::showdown_scan<W>(ix, b, rp, pay, op, simd);
}

void run_scan_w(int W, bool fold, const gs::RiverTerminalIndex& ix, int b, const float* const* rp,
                const float* pay, float* const* op, int simd = 0, bool raked = false) {
  const int kind = fold ? 1 : raked ? 2 : 0;
  switch (W) {
    case 1: return run_scan<1>(kind, ix, b, rp, pay, op, simd);
    case 4: return run_scan<4>(kind, ix, b, rp, pay, op, simd);
    case 8: return run_scan<8>(kind, ix, b, rp, pay, op, simd);
    case 16: return run_scan<16>(kind, ix, b, rp, pay, op, simd);
  }
  CHECK(false);
}

bool same_bits(const std::vector<float>& a, const std::vector<float>& b) {
  return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}

// SIMD widths (docs/design/multiplatform.md §11.2): every lane does the same operations at every vector width
// and lane count, so W = 4, 8, 16 at simd 4, 8, 16 (and the default) give bitwise identical rows, out of place
// and in place, for showdowns, folds and raked showdowns.
void check_simd_widths(const gs::RiverTerminalIndex& ix, std::mt19937& rng) {
  const int nt = ix.n_trav(), no = ix.n_opp(), n = std::max(nt, no);
  const float pay[16] = {1.f, -2.f, 0.5f, 3.f, 1.f, 1.f, -1.f, 0.25f, 7.f, -0.5f, 2.f, 1.5f, -3.f, 0.1f, 1.f, -1.f};
  for (int b = 0; b < ix.n_boards(); ++b) {
    std::vector<std::vector<float>> reach(16);
    for (auto& r : reach) r = random_reach(rng, no);
    for (int kind = 0; kind < 3; ++kind) {
      auto run = [&](int W, int simd, bool in_place) {
        std::vector<std::vector<float>> rows(W);
        const float* rp[16];
        float* op[16];
        for (int w = 0; w < W; ++w) {
          rows[w] = in_place ? reach[w] : std::vector<float>(nt, std::nanf(""));
          rows[w].resize(n, 9.f);
          rp[w] = in_place ? rows[w].data() : reach[w].data();
          op[w] = rows[w].data();
        }
        run_scan_w(W, kind == 1, ix, b, rp, pay, op, simd, kind == 2);
        for (auto& r : rows) r.resize(nt);
        return rows;
      };
      const auto ref = run(16, 4, false);
      for (int W : {4, 8, 16})
        for (int simd : {4, 8, 16, 0})
          for (bool in_place : {false, true}) {
            const auto rows = run(W, simd, in_place);
            for (int w = 0; w < W; ++w) CHECK(same_bits(rows[w], ref[w]));
          }
    }
  }
}

void check_all_kernels(const gs::RiverTerminalIndex& ix, std::mt19937& rng) {
  const int nt = ix.n_trav(), no = ix.n_opp();
  const float pay[16] = {1.f, -2.f, 0.5f, 3.f, 1.f, 1.f, -1.f, 0.25f, 7.f, -0.5f, 2.f, 1.5f, -3.f, 0.1f, 1.f, -1.f};
  for (int b = 0; b < ix.n_boards(); ++b) {
    std::vector<std::vector<float>> reach(16);
    for (auto& r : reach) r = random_reach(rng, no);
    std::vector<float> ref(nt), got(nt);
    std::vector<std::vector<float>> outs(16, std::vector<float>(nt));
    const float* rp[16];
    float* op[16];
    for (int w = 0; w < 16; ++w) {
      rp[w] = reach[w].data();
      op[w] = outs[w].data();
    }

    // f64 references
    gs::showdown_naive(ix, b, rp[0], pay[0], ref.data());
    gs::showdown_sweep_f64(ix, b, rp[0], pay[0], got.data());
    CHECK(rel_err(ref, got, reach[0]) < 1e-6);
    gs::fold_naive(ix, b, rp[0], pay[0], ref.data());
    gs::fold_bins_f64(ix, b, rp[0], pay[0], got.data());
    CHECK(rel_err(ref, got, reach[0]) < 1e-6);

    // f32 scan kernels, every lane count
    for (bool fold : {false, true})
      for (int W : {1, 4, 8, 16}) {
        for (auto& o : outs) std::fill(o.begin(), o.end(), std::nanf(""));
        run_scan_w(W, fold, ix, b, rp, pay, op);
        for (int w = 0; w < W; ++w) {
          if (fold) gs::fold_naive(ix, b, rp[w], pay[w], ref.data());
          else gs::showdown_naive(ix, b, rp[w], pay[w], ref.data());
          CHECK(rel_err(ref, outs[w], reach[w]) < 1e-5 * std::fabs(pay[w]) + 1e-12);
        }
      }
  }
}

// In place: out[w] == reach[w] (rows of max(n_trav, n_opp) floats), as in the solver's scratch rows.
void check_in_place(const gs::RiverTerminalIndex& ix, std::mt19937& rng) {
  const int nt = ix.n_trav(), no = ix.n_opp(), n = std::max(nt, no);
  const float pay[16] = {1.f, -2.f, 0.5f, 3.f, 1.f, 1.f, -1.f, 0.25f, 7.f, -0.5f, 2.f, 1.5f, -3.f, 0.1f, 1.f, -1.f};
  std::vector<float> ref(nt);
  for (int b = 0; b < ix.n_boards(); ++b)
    for (bool fold : {false, true})
      for (int W : {1, 4, 8, 16}) {
        std::vector<std::vector<float>> reach(W), rows(W);
        float* p[16];
        for (int w = 0; w < W; ++w) {
          reach[w] = random_reach(rng, no);
          rows[w] = reach[w];
          rows[w].resize(n, 9.f);
          p[w] = rows[w].data();
        }
        run_scan_w(W, fold, ix, b, p, pay, p);
        for (int w = 0; w < W; ++w) {
          if (fold) gs::fold_naive(ix, b, reach[w].data(), pay[w], ref.data());
          else gs::showdown_naive(ix, b, reach[w].data(), pay[w], ref.data());
          rows[w].resize(nt);
          CHECK(rel_err(ref, rows[w], reach[w]) < 1e-5 * std::fabs(pay[w]) + 1e-12);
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
    check_in_place(ix, rng);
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
  check_in_place(ix, rng);

  auto reach = random_reach(rng, ix.n_opp());
  std::vector<float> out(ix.n_trav());
  gs::showdown_sweep_f64(ix, 0, reach.data(), 1.f, out.data());
  CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == 0.f; }));
}

TEST(terminal_eval_simd_widths_bitwise_identical) {
  std::mt19937 rng(31);
  std::printf("    default simd width %d\n", gs::default_simd_width());
  CHECK(gs::default_simd_width() == 4 || gs::default_simd_width() == 8 || gs::default_simd_width() == 16);
  for (auto [t, o] : {std::pair{250, 300}, {13, 29}, {1, 1}, {1326, 1326}}) {
    std::vector<std::array<gs::Card, 5>> boards = {random_board(rng), random_board(rng)};
    gs::RiverTerminalIndex ix(random_range(rng, t), random_range(rng, o), boards);
    check_simd_widths(ix, rng);
  }
  // Identical ranges (same-hand terms) and a board that plays.
  auto range = random_range(rng, 400);
  using gs::make_card;
  gs::RiverTerminalIndex ix(range, range,
                            {{make_card(12, 3), make_card(11, 3), make_card(10, 3), make_card(9, 3), make_card(8, 3)},
                             random_board(rng)});
  check_simd_widths(ix, rng);
}

TEST(terminal_eval_small_and_odd_ranges) {
  // Hand counts that are not multiples of 4 (tails of the 4-hand output blocks and the interleave), tiny
  // ranges, a single hand, and full ranges.
  std::mt19937 rng(23);
  for (auto [t, o] : {std::pair{1, 1}, {3, 5}, {7, 2}, {13, 29}, {1326, 1326}, {1326, 3}}) {
    std::vector<std::array<gs::Card, 5>> boards = {random_board(rng), random_board(rng)};
    gs::RiverTerminalIndex ix(random_range(rng, t), random_range(rng, o), boards);
    check_all_kernels(ix, rng);
    check_in_place(ix, rng);
  }
}
