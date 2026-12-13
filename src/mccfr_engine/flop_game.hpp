// MC14: a standalone three-way postflop spot as a gs::mccfr Game (docs/design/mc14.md §6): the abstracted
// three-way postflop of nlhe_mccfr without a preflop tree in front.
//
//  * Public tree: the spot's N-seat tree (spot::MultiwayTree of spot::compile_multiway), node for node (ids,
//    order). Game player k = the spot's seat k (postflop order). A seat that folds joins `exited` (the hand goes
//    on between the others); turn and river chance nodes have one child (the cards reach the strategies through
//    the classes below them).
//  * Classes: the actor's card bucket on the street (Bucketing, the blueprint's abstraction: imperfect recall
//    across streets), or with Classes::kCombos the actor's combo (1,326): exact, perfect-recall information on a
//    spot that starts on the river (one street), for exact best responses.
//  * Chance: the spot's board prefix stays; the remaining board cards and the three hands are dealt from one deck
//    by rejection (each seat's combo from its range weights, again on any card conflict): true card removal,
//    folded seats' cards included.
//  * Terminals: exactly gs::settle_pots on the dealt cards (tests check), with the pot at the root as dead money:
//    main and side pots from the seats' postflop chips, uncalled chips returned, folded seats' chips dead, odd
//    chips to the first winner in seat order, rake on the whole pot (rate, cap). Utilities are chips relative to
//    the root (a seat's share of the pot it wins minus its postflop chips; the starting pot is a gain to share).
//  * EnumerableGame on river spots: every deal of three non-conflicting combos with its weight product.
#pragma once

#include <array>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/mccfr/game.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "gpusolver/showdown.hpp"
#include "mccfr_engine/buckets.hpp"
#include "spot/spot.hpp"

namespace gs::mccfr::nlhe {

class FlopGame {
 public:
  static constexpr int kPlayers = 3;
  enum class Classes { kBuckets, kCombos };

  struct Deal {
    std::array<Hole, kPlayers> hole{};
    std::array<uint16_t, kPlayers> combo{};
    std::array<Card, 5> board{};
    std::array<HandRank, kPlayers> rank{};
    std::array<std::array<uint16_t, 3>, kPlayers> bucket{};
    uint32_t ranked = 0, bucketed = 0;
  };

  // Throws std::invalid_argument: a spot that is not three seats, kBuckets without buckets, kCombos on a spot
  // that does not start on the river, ranges that cannot be dealt with the board (ranges_dealable), or that deal
  // so rarely that none of kTrialDeals trial deals succeeds (as PreflopGame).
  static constexpr uint64_t kTrialDeals = uint64_t(1) << 20;
  FlopGame(const spot::MultiwaySpot& spot, std::shared_ptr<const Bucketing> buckets, Classes classes = Classes::kBuckets);
  // Bucket-callback form (no Bucketing file needed, e.g. evaluating a copied AbstractRootPolicy).
  using BucketFn = std::function<uint16_t(int slot, Hole hole, const Card* board)>;
  FlopGame(const spot::MultiwaySpot& spot, std::array<uint32_t, 3> bucket_counts, BucketFn bucket_fn);

  int num_players() const { return kPlayers; }
  const PublicTree& tree() const { return pub_; }
  const spot::MultiwayTree& template_tree() const { return *mt_; }
  const spot::MultiwaySpot& spot() const { return spot_; }
  Classes classes() const { return classes_; }
  int street_slot(uint32_t node) const { return int(street_[node]); }
  const std::vector<Card>& board_prefix() const { return spot_.board; }

  void deal(RngStream& rng, Deal& d) const;
  uint32_t infoset_class(uint32_t node, Deal& d) const {
    const PublicNode& n = pub_.nodes[node];
    if (classes_ == Classes::kCombos) return d.combo[n.actor];
    return bucket_of(d, n.actor, street_[node]);
  }
  uint32_t chance_child(uint32_t, Deal&) const { return 0; }
  double utility(uint32_t node, int player, Deal& d) const;
  uint16_t bucket_of(Deal& d, int seat, int slot) const {
    const uint32_t bit = 1u << (3 * seat + slot);
    if (!(d.bucketed & bit)) {
      d.bucket[size_t(seat)][size_t(slot)] =
          buckets_ ? buckets_->bucket(slot, d.hole[size_t(seat)], d.board.data())
                   : bucket_fn_(slot, d.hole[size_t(seat)], d.board.data());
      d.bucketed |= bit;
    }
    return d.bucket[size_t(seat)][size_t(slot)];
  }
  // The seat's postflop chips at a node (its commitment since the root).
  double paid_at(uint32_t node, int seat) const { return double(mt_->node(node).commit[size_t(seat)]); }
  // The settle_pots input of a terminal (tests); throws std::invalid_argument for another node.
  PotInput pot_input(uint32_t node) const;
  const RakeRule& rake() const { return rake_; }

  // Every deal of a spot that starts on the river (EnumerableGame): f(Deal&, probability).
  template <class F>
  void for_each_deal(F&& f) const {
    if (spot_.board.size() != 5) throw std::logic_error("FlopGame::for_each_deal: river spots only");
    const auto& c0 = combos_[0];
    const auto& c1 = combos_[1];
    const auto& c2 = combos_[2];
    double total = 0;
    for (int pass = 0; pass < 2; ++pass)
      for (size_t i = 0; i < c0.size(); ++i)
        for (size_t j = 0; j < c1.size(); ++j) {
          if (combo_mask(c0[i]) & combo_mask(c1[j])) continue;
          for (size_t k = 0; k < c2.size(); ++k) {
            const CardMask m = combo_mask(c2[k]);
            if (m & (combo_mask(c0[i]) | combo_mask(c1[j]))) continue;
            const double w = double(w_[0][i]) * w_[1][j] * w_[2][k];
            if (pass == 0) {
              total += w;
              continue;
            }
            Deal d{};
            std::copy(spot_.board.begin(), spot_.board.end(), d.board.begin());
            set_hole(d, 0, c0[i]);
            set_hole(d, 1, c1[j]);
            set_hole(d, 2, c2[k]);
            f(d, w / total);
          }
        }
  }

 private:
  static void set_hole(Deal& d, int s, uint16_t c) {
    d.combo[size_t(s)] = c;
    d.hole[size_t(s)] = combo_hole(c);
  }
  HandRank rank_of(Deal& d, int s) const;
  bool try_holes(RngStream& rng, Deal& d, CardMask& used) const;  // the three hands; false on a card conflict
  void check_dealable() const;

  struct Term {
    uint32_t live = 0;  // seats still in
    Pots pots;
    std::array<double, kPlayers> paid{};  // postflop chips
    double cap = 0;
    bool raked = false;
  };

  void init_game();

  spot::MultiwaySpot spot_;
  std::shared_ptr<const Bucketing> bucket_owner_;
  const Bucketing* buckets_ = nullptr;
  std::array<uint32_t, 3> bucket_counts_{};
  BucketFn bucket_fn_;
  Classes classes_;
  std::unique_ptr<spot::MultiwayTree> mt_;
  PublicTree pub_;
  std::vector<uint8_t> street_;
  std::vector<int32_t> term_of_;
  std::vector<Term> terms_;
  RakeRule rake_;
  Chips odd_unit_ = 1;
  // Per seat: the combos of its range that miss the board prefix, their weights and running sums.
  std::array<std::vector<uint16_t>, kPlayers> combos_;
  std::array<std::vector<float>, kPlayers> w_;
  std::array<std::vector<double>, kPlayers> cum_;
};

static_assert(EnumerableGame<FlopGame>);

// MC14 quality measures on spots too large to enumerate (mc14.md §7): the game on a fixed sample of n deals
// (each with probability 1/n), so mccfr::evaluate_exact gives each seat's value and best response on the sample.
// The best response picks per (node, class) against the sample: an upward-biased estimate of the abstraction's
// best response that shrinks as n grows (report it with n).
class SampledFlopGame {
 public:
  using Deal = FlopGame::Deal;
  SampledFlopGame(const FlopGame& g, uint64_t n, uint64_t seed) : g_(&g) {
    deals_.resize(size_t(n));
    for (uint64_t i = 0; i < n; ++i) {
      RngStream rng(seed, i, 0, RngPurpose::kValuePass);
      g.deal(rng, deals_[size_t(i)]);
    }
  }
  int num_players() const { return g_->num_players(); }
  const PublicTree& tree() const { return g_->tree(); }
  void deal(RngStream& rng, Deal& d) const { g_->deal(rng, d); }
  uint32_t infoset_class(uint32_t node, Deal& d) const { return g_->infoset_class(node, d); }
  uint32_t chance_child(uint32_t node, Deal& d) const { return g_->chance_child(node, d); }
  double utility(uint32_t node, int player, Deal& d) const { return g_->utility(node, player, d); }
  template <class F>
  void for_each_deal(F&& f) const {
    const double p = 1.0 / double(deals_.size());
    for (Deal d : deals_) f(d, p);
  }

 private:
  const FlopGame* g_;
  std::vector<Deal> deals_;
};

static_assert(EnumerableGame<SampledFlopGame>);

}  // namespace gs::mccfr::nlhe
