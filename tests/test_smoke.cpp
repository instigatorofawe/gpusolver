#include <omp/HandEvaluator.h>

#include <algorithm>
#include <vector>

#include "gpusolver/build_info.hpp"
#include "test_framework.hpp"

namespace {
// OMPEval card index: 4 * rank + suit, rank 0..12 = 2..A.
unsigned card(int rank, int suit) { return 4u * rank + suit; }

omp::Hand hand(std::initializer_list<unsigned> cards) {
  omp::Hand h = omp::Hand::empty();
  for (unsigned c : cards) h += omp::Hand(c);
  return h;
}
}  // namespace

namespace {
// A temporary whose accessor returns a reference into it, as McTree(...).counts() does.
struct Holder {
  std::vector<long> v;
  explicit Holder(long x) : v(64, x) {}
  ~Holder() { std::fill(v.begin(), v.end(), -1); }
  const std::vector<long>& values() const { return v; }
};
}  // namespace

// CHECK_EQ keeps the operands' temporaries alive through the comparison (health1.md, ASan finding A2): the old
// macro bound `const auto&` to `Holder(7).values()[3]` and then read the destroyed holder's storage (ASan:
// stack-use-after-scope; without ASan the comparison read -1 or freed memory).
TEST(test_framework_check_eq_keeps_temporaries_alive) {
  const int before = gs::test::failures();
  CHECK_EQ(Holder(7).values()[3], 7L);
  CHECK_EQ(Holder(5).values().size(), size_t(64));
  CHECK_EQ(gs::test::failures(), before);
}

TEST(build_info_mentions_version) { CHECK(gs::build_info().find("gpusolver") != std::string::npos); }

TEST(ompeval_category_ordering) {
  omp::HandEvaluator ev;
  // Board: As Ks Qs 7d 2c
  const auto royal = ev.evaluate(hand({card(12, 0), card(11, 0), card(10, 0), card(5, 1), card(0, 2),
                                       card(9, 0), card(8, 0)}));  // + Js Ts
  const auto two_pair = ev.evaluate(hand({card(12, 0), card(11, 0), card(10, 0), card(5, 1), card(0, 2),
                                          card(12, 1), card(11, 1)}));  // + Ah Kh
  const auto high = ev.evaluate(hand({card(12, 0), card(11, 0), card(10, 0), card(5, 1), card(0, 2),
                                      card(3, 1), card(4, 2)}));  // + 5h 6c
  CHECK_EQ(royal / omp::HAND_CATEGORY_OFFSET, 9u);
  CHECK_EQ(two_pair / omp::HAND_CATEGORY_OFFSET, 3u);
  CHECK_EQ(high / omp::HAND_CATEGORY_OFFSET, 1u);
  CHECK(royal > two_pair && two_pair > high);
}

TEST(ompeval_board_plays_tie) {
  omp::HandEvaluator ev;
  // Board is a broadway straight; two different low hole-card holdings tie.
  auto board = {card(12, 0), card(11, 1), card(10, 2), card(9, 3), card(8, 0)};
  omp::Hand b = hand(board);
  CHECK_EQ(ev.evaluate(b + omp::Hand(card(0, 1)) + omp::Hand(card(1, 2))),
           ev.evaluate(b + omp::Hand(card(2, 1)) + omp::Hand(card(3, 2))));
}

#include <Eigen/Core>

TEST(eigen_vectorized_map_over_external_buffer) {
#if defined(__aarch64__) && !defined(EIGEN_VECTORIZE_NEON)
  CHECK(false);  // expect NEON vectorization on arm64
#elif defined(__x86_64__) && !defined(EIGEN_VECTORIZE_SSE2)
  CHECK(false);  // expect at least SSE2 on x86-64 (AVX / AVX-512 with -march=native)
#endif
  // Eigen maps over preallocated storage: no heap allocation inside the solve.
  alignas(64) static float reach[1024], strat[1024], out[1024];
  for (int i = 0; i < 1024; ++i) {
    reach[i] = 1.f;
    strat[i] = 0.25f;
  }
  using Vec = Eigen::Map<Eigen::ArrayXf, Eigen::Aligned64>;
  Vec r(reach, 1024), s(strat, 1024), o(out, 1024);
  o = r * s;
  CHECK_NEAR(o.sum(), 256.0, 1e-4);
}
