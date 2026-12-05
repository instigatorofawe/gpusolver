#include <omp/HandEvaluator.h>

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
