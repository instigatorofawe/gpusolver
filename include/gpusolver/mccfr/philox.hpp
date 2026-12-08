// Counter-based random numbers for MCCFR: Philox4x32-10 (Salmon, Moraes, Dror & Shaw 2011, "Parallel Random
// Numbers: As Easy as 1, 2, 3", SC'11), written in-repo (docs/design/mccfr.md §4).
//
// Every random number is a pure function of (seed, t, seat, purpose, draw index), whatever thread draws it:
//   key     = (low word of seed, high word of seed)
//   counter = (draw index, seat | purpose << 8, low word of t, high word of t)
// One block gives four u32; a stream hands them out in order and moves to the next draw index when they are
// used up. A uniform double in [0, 1) takes 53 bits from two words.
#pragma once

#include <array>
#include <cstdint>

namespace gs::mccfr {

// What a stream is used for (the `purpose` field of the counter).
// kPrune (MC10): one uniform per traversal deciding whether it is a pruned one (negative-regret pruning).
enum class RngPurpose : uint32_t { kTraversal = 0, kAveragePass = 1, kValuePass = 2, kPrune = 3 };

struct Philox4x32 {
  using Counter = std::array<uint32_t, 4>;
  using Key = std::array<uint32_t, 2>;

  // Philox4x32 with 10 rounds: the reference parameters of Random123.
  static constexpr Counter block(Counter c, Key k) {
    constexpr uint32_t kM0 = 0xD2511F53u, kM1 = 0xCD9E8D57u;
    constexpr uint32_t kW0 = 0x9E3779B9u, kW1 = 0xBB67AE85u;
    for (int r = 0; r < 10; ++r) {
      if (r) {
        k[0] += kW0;
        k[1] += kW1;
      }
      const uint64_t p0 = uint64_t(kM0) * c[0];
      const uint64_t p1 = uint64_t(kM1) * c[2];
      c = {uint32_t(p1 >> 32) ^ c[1] ^ k[0], uint32_t(p1), uint32_t(p0 >> 32) ^ c[3] ^ k[1], uint32_t(p0)};
    }
    return c;
  }
};

class RngStream {
 public:
  RngStream(uint64_t seed, uint64_t t, uint32_t seat, RngPurpose purpose)
      : key_{uint32_t(seed), uint32_t(seed >> 32)},
        ctr_{0, seat | (uint32_t(purpose) << 8), uint32_t(t), uint32_t(t >> 32)} {}

  uint32_t next_u32() {
    if (pos_ == 4) {
      buf_ = Philox4x32::block(ctr_, key_);
      ++ctr_[0];
      pos_ = 0;
    }
    return buf_[pos_++];
  }

  // Uniform in [0, 1) with 53 random bits (two words).
  double uniform() {
    const uint64_t a = next_u32() >> 5, b = next_u32() >> 6;
    return double(a * 67108864u + b) * (1.0 / 9007199254740992.0);
  }

  // Uniform integer in [0, n), n >= 1, exact (Lemire's multiply-shift with rejection).
  uint32_t below(uint32_t n) {
    uint64_t m = uint64_t(next_u32()) * n;
    uint32_t lo = uint32_t(m);
    if (lo < n) {
      const uint32_t threshold = uint32_t(-n) % n;
      while (lo < threshold) {
        m = uint64_t(next_u32()) * n;
        lo = uint32_t(m);
      }
    }
    return uint32_t(m >> 32);
  }

  // Number of blocks consumed so far (the next draw index).
  uint32_t draws() const { return ctr_[0]; }

 private:
  Philox4x32::Key key_;
  Philox4x32::Counter ctr_;
  Philox4x32::Counter buf_{};
  int pos_ = 4;
};

}  // namespace gs::mccfr
