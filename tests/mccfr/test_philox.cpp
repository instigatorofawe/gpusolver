// Philox4x32-10 and the RNG streams of the MCCFR core (mccfr.md §4).
#include <cstdint>
#include <set>

#include "gpusolver/mccfr/philox.hpp"
#include "test_framework.hpp"

using namespace gs::mccfr;

TEST(mccfr_philox_known_answers) {
  // Random123's kat_vectors for philox4x32 with 10 rounds.
  auto r = Philox4x32::block({0, 0, 0, 0}, {0, 0});
  CHECK_EQ(r[0], 0x6627e8d5u);
  CHECK_EQ(r[1], 0xe169c58du);
  CHECK_EQ(r[2], 0xbc57ac4cu);
  CHECK_EQ(r[3], 0x9b00dbd8u);
  r = Philox4x32::block({0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu}, {0xffffffffu, 0xffffffffu});
  CHECK_EQ(r[0], 0x408f276du);
  CHECK_EQ(r[1], 0x41c83b0eu);
  CHECK_EQ(r[2], 0xa20bc7c6u);
  CHECK_EQ(r[3], 0x6d5451fdu);
  r = Philox4x32::block({0x243f6a88u, 0x85a308d3u, 0x13198a2eu, 0x03707344u}, {0xa4093822u, 0x299f31d0u});
  CHECK_EQ(r[0], 0xd16cfe09u);
  CHECK_EQ(r[1], 0x94fdccebu);
  CHECK_EQ(r[2], 0x5001e420u);
  CHECK_EQ(r[3], 0x24126ea1u);
}

TEST(mccfr_philox_stream_layout) {
  // Counter = (draw index, seat | purpose << 8, t low, t high); key = seed (low, high).
  const uint64_t seed = 0x0123456789abcdefull, t = 0x00000005deadbeefull;
  RngStream s(seed, t, 3, RngPurpose::kAveragePass);
  for (uint32_t draw = 0; draw < 3; ++draw) {
    const auto b = Philox4x32::block({draw, 3u | 1u << 8, uint32_t(t), uint32_t(t >> 32)},
                                     {uint32_t(seed), uint32_t(seed >> 32)});
    for (int i = 0; i < 4; ++i) CHECK_EQ(s.next_u32(), b[size_t(i)]);
  }
  CHECK_EQ(s.draws(), 3u);
  // A pure function of (seed, t, seat, purpose): two streams agree; changing any field changes the numbers.
  RngStream a(7, 11, 2, RngPurpose::kTraversal), b(7, 11, 2, RngPurpose::kTraversal);
  for (int i = 0; i < 100; ++i) CHECK_EQ(a.next_u32(), b.next_u32());
  std::set<uint32_t> firsts;
  firsts.insert(RngStream(7, 11, 2, RngPurpose::kTraversal).next_u32());
  firsts.insert(RngStream(8, 11, 2, RngPurpose::kTraversal).next_u32());
  firsts.insert(RngStream(7, 12, 2, RngPurpose::kTraversal).next_u32());
  firsts.insert(RngStream(7, 11, 3, RngPurpose::kTraversal).next_u32());
  firsts.insert(RngStream(7, 11, 2, RngPurpose::kAveragePass).next_u32());
  firsts.insert(RngStream(7, 11, 2, RngPurpose::kValuePass).next_u32());
  CHECK_EQ(firsts.size(), size_t(6));
}

TEST(mccfr_philox_uniform_and_below) {
  RngStream s(1, 0, 0, RngPurpose::kTraversal);
  double sum = 0;
  const int n = 200000;
  for (int i = 0; i < n; ++i) {
    const double u = s.uniform();
    CHECK(u >= 0 && u < 1);
    sum += u;
  }
  CHECK_NEAR(sum / n, 0.5, 0.005);
  // below(n): every value in range, roughly uniform (6 bins, chi-square far below a 1e-6 tail of 5 dof: 35).
  int bins[6] = {};
  for (int i = 0; i < 60000; ++i) {
    const uint32_t v = s.below(6);
    CHECK(v < 6);
    if (v < 6) ++bins[v];
  }
  double chi2 = 0;
  for (int b : bins) chi2 += (b - 10000.0) * (b - 10000.0) / 10000.0;
  CHECK(chi2 < 35);
  CHECK_EQ(s.below(1), 0u);
}
