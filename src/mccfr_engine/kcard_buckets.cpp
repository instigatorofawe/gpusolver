// Postflop card buckets for K-card hands (PL8): see kcard_buckets.hpp.
#include "mccfr_engine/kcard_buckets.hpp"

#include <cstring>
#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>

#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/merged_index.hpp"

namespace gs::mccfr::variant {

namespace {

std::string counts_text(int k, std::array<uint32_t, 3> b) {
  return std::to_string(k) + ":" + std::to_string(b[0]) + "," + std::to_string(b[1]) + "," + std::to_string(b[2]);
}

void check_counts(std::array<uint32_t, 3> b) {
  for (uint32_t x : b)
    if (x == 0) throw std::invalid_argument("bucket counts must be positive");
}

static_assert(std::is_trivially_copyable_v<MergedBoard>, "MergedBoard lives in a BoardState");
static_assert(sizeof(MergedBoard) <= sizeof(CardBucketing::BoardState::bytes), "BoardState too small for MergedBoard");
static_assert(alignof(MergedBoard) <= 16, "BoardState alignment");

class MergedMod final : public CardBucketing {
 public:
  MergedMod(int k, std::array<uint32_t, 3> b) : k_(k), b_(b), fp_("synthetic:merged:" + counts_text(k, b)) {
    if (k < 4 || k > 6) throw std::invalid_argument("merged_mod_bucketing: K must be 4..6");
    check_counts(b);
    for (int s = 0; s < 3; ++s) ix_[size_t(s)] = &merged_indexer(k, 3 + s);
  }
  int hole_cards() const override { return k_; }
  uint32_t buckets(int slot) const override { return b_[size_t(slot)]; }
  const std::string& fingerprint() const override { return fp_; }
  void prepare(int slot, const Card* board, BoardState& st) const override {
    const MergedBoard mb = ix_[size_t(slot)]->prepare(std::span<const Card>(board, size_t(3 + slot)));
    std::memcpy(st.bytes, &mb, sizeof mb);
  }
  uint32_t bucket(int slot, const HoleCards& h, const BoardState& st) const override {
    MergedBoard mb;
    std::memcpy(&mb, st.bytes, sizeof mb);
    return uint32_t(mb.index(h) % b_[size_t(slot)]);
  }

 private:
  int k_;
  std::array<uint32_t, 3> b_;
  std::string fp_;
  std::array<const MergedIndexer*, 3> ix_{};
};

class IsoMod final : public CardBucketing {
 public:
  IsoMod(int k, std::array<uint32_t, 3> b) : k_(k), b_(b), fp_("synthetic:iso:" + counts_text(k, b)) {
    if (k < 2 || k > 6) throw std::invalid_argument("iso_mod_bucketing: K must be 2..6");
    check_counts(b);
    for (int s = 0; s < 3; ++s) ix_[size_t(s)] = std::make_unique<RoundIndexer>(RoundSpec{uint8_t(k), uint8_t(3 + s)});
  }
  int hole_cards() const override { return k_; }
  uint32_t buckets(int slot) const override { return b_[size_t(slot)]; }
  const std::string& fingerprint() const override { return fp_; }
  void prepare(int slot, const Card* board, BoardState& st) const override {
    std::memcpy(st.bytes, board, size_t(3 + slot) * sizeof(Card));
  }
  uint32_t bucket(int slot, const HoleCards& h, const BoardState& st) const override {
    Card c[kMaxHandCards + 5];
    for (int i = 0; i < k_; ++i) c[i] = h.c[size_t(i)];
    std::memcpy(c + k_, st.bytes, size_t(3 + slot) * sizeof(Card));
    return uint32_t(ix_[size_t(slot)]->index(std::span<const Card>(c, size_t(k_ + 3 + slot))) % b_[size_t(slot)]);
  }

 private:
  int k_;
  std::array<uint32_t, 3> b_;
  std::string fp_;
  std::array<std::unique_ptr<RoundIndexer>, 3> ix_;
};

class Holdem final : public CardBucketing {
 public:
  explicit Holdem(std::shared_ptr<const nlhe::Bucketing> b) : b_(std::move(b)) {
    if (!b_ || b_->empty()) throw std::invalid_argument("holdem_bucketing: an empty bucketing");
  }
  int hole_cards() const override { return 2; }
  uint32_t buckets(int slot) const override { return b_->buckets(slot); }
  const std::string& fingerprint() const override { return b_->fingerprint(); }
  void prepare(int slot, const Card* board, BoardState& st) const override {
    std::memcpy(st.bytes, board, size_t(3 + slot) * sizeof(Card));
  }
  uint32_t bucket(int slot, const HoleCards& h, const BoardState& st) const override {
    Card board[5];
    std::memcpy(board, st.bytes, size_t(3 + slot) * sizeof(Card));
    return b_->bucket(slot, Hole{h.c[1], h.c[0]}, board);
  }

 private:
  std::shared_ptr<const nlhe::Bucketing> b_;
};

}  // namespace

std::shared_ptr<const CardBucketing> merged_mod_bucketing(int k, std::array<uint32_t, 3> buckets) {
  return std::make_shared<MergedMod>(k, buckets);
}
std::shared_ptr<const CardBucketing> iso_mod_bucketing(int k, std::array<uint32_t, 3> buckets) {
  return std::make_shared<IsoMod>(k, buckets);
}
std::shared_ptr<const CardBucketing> holdem_bucketing(std::shared_ptr<const nlhe::Bucketing> b) {
  return std::make_shared<Holdem>(std::move(b));
}

}  // namespace gs::mccfr::variant
