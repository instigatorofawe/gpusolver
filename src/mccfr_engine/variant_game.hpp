// The preflop game of the MCCFR core for any variant: hold'em and Omaha (PL8; docs/design/pl8.md §2.2, plo_scope.md
// §4.1.1).
//
// A gs::mccfr Game over MC3's compiled PreflopTree (PL3r's pot-limit trees included), with the semantics of the NLHE
// game (nlhe_game.hpp) and the card layer of a GameVariant (game_variant.hpp):
//
//  * Public tree: the PreflopTree's nodes one for one, then (with a blueprint) the postflop templates' nodes, the
//    numbering of nlhe::Blueprint. Preflop decisions have the variant's preflop classes (169 / 16,432 / 134,459 /
//    962,988), averaged by the Pluribus-style pass; postflop decisions the actor's bucket on that street
//    (CardBucketing), averaged by SWA.
//  * Chance: one deck, a fresh full deal per traversal: K hole cards per seat and five board cards, true card
//    removal between every seat, folded ones included. Full ranges with equal weights by a partial Fisher-Yates
//    shuffle (K x N + 5 swaps; at K = 2 the NLHE game's exact use of the stream); weighted ranges by per-seat alias
//    tables over hand ids with positive weight and rejection of the whole deal on a card conflict. A restricted flop
//    set (MC11c) deals its flop first.
//  * Showdowns: hold'em ranks by BoardEval (7 cards, as the NLHE game); Omaha ranks by evaluate_omaha (exactly two
//    hole cards and three board cards, plo.md §3.5), computed lazily per seat and deal.
//  * Terminals: every fold, all-in and flop-root terminal is settled exactly as gs::settle_pots settles it (main and
//    side pots, uncalled chips returned, antes dead, odd chips to the first winner in seat order, rake on a pot that
//    saw a board, cap tiers): the NLHE game's Terminal records and arithmetic, copied (pl8.md §7 decision 2). A flop
//    root without postflop is the equity leaf: the live hands shown down on the dealt board. EQR leaves, exact
//    heads-up expectations (hu_combo) and the independent-classes model need class equity tables that do not exist
//    for Omaha (plo_scope.md §5.5): the constructor refuses an EQR tree.
//  * Postflop (MC10 / MC14 blueprints): a flop root that matches a tree.postflop entry is a chance node over its
//    template (heads-up closed form, three-way Terminal records), as in the NLHE game. The templates come from the
//    spot layer's projection, which carries game.limit (pot-limit trees for a pot-limit spot).
//
// At K = 2 (variant nlhe) the game reproduces the NLHE game's tables bit for bit on the settings both support
// (tests/mccfr_engine/test_pl8_regression.cpp). Utilities are chips, zero-sum without rake. The game is copyable data
// plus pointers to the tree, the blueprint and the bucketing, which must outlive it.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/mccfr/game.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/showdown.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/game_variant.hpp"
#include "mccfr_engine/kcard_buckets.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs::mccfr::variant {

namespace rules = gs::mccfr::rules;
using nlhe::Blueprint;
using nlhe::PostflopRoot;
using nlhe::Terminal;

struct GameSettings {
  GameVariant variant = GameVariant::of(Variant::kPlo4);
  RakeRule rake;
  // Per seat, the initial weight of each hand id (hold'em: 1,326 in combo order; Omaha: C(52, K) in colex order);
  // empty = every seat's full range. PLO6 takes full ranges only. Read by the constructor and then released: the
  // game's settings() keep this empty (the alias tables hold the weighted hands).
  std::vector<std::vector<float>> weights;
  // MC10 / MC14 postflop (both or neither; null: flop roots are equity leaves). The bucketing's K must be the
  // variant's.
  std::shared_ptr<const Blueprint> blueprint;
  std::shared_ptr<const CardBucketing> buckets;
  // Negative-regret pruning threshold factor (nlhe::GameSettings::prune_c).
  double prune_c = 1000;
  // MC11c: the flops a deal may have; empty = any flop.
  std::vector<nlhe::GameSettings::Flop> flops;
};

struct Deal {
  std::array<HoleCards, kMaxSeats> hole{};  // K ascending cards per seat
  std::array<uint32_t, kMaxSeats> cls{};    // preflop class per seat
  std::array<Card, 5> board{};
  std::array<HandRank, kMaxSeats> rank{};
  uint32_t ranked = 0;  // bit s: rank[s] is computed
  bool board_ready = false;
  BoardEval eval;       // hold'em: the board, prepared on first use
  std::array<std::array<uint32_t, 3>, kMaxSeats> bucket{};
  uint32_t bucketed = 0;  // bit 3 x seat + slot
  uint8_t prepared = 0;   // bit slot: bstate[slot] is prepared
  std::array<CardBucketing::BoardState, 3> bstate;
};

class VariantGame {
 public:
  using Deal = variant::Deal;

  // Throws std::invalid_argument for settings the game cannot play: a tree of another variant, more seats than the
  // deck deals, weights of the wrong size or an empty range, PLO6 weighted ranges, ranges that cannot be dealt
  // together (or almost never), EQR leaves, a bucketing of another K.
  VariantGame(const rules::PreflopTree& tree, GameSettings settings);

  int num_players() const { return n_; }
  const PublicTree& tree() const { return pub_; }
  const rules::PreflopTree& rules_tree() const { return *tree_; }
  const GameSettings& settings() const { return settings_; }
  const GameVariant& variant() const { return settings_.variant; }
  const PreflopClasses& classes() const { return *classes_; }
  bool full_ranges() const { return full_; }
  bool has_flop_roots() const { return tree_->counts().flop_roots > 0; }

  void deal(RngStream& rng, Deal& d) const;
  static constexpr uint64_t kTrialDeals = uint64_t(1) << 20;
  static constexpr uint64_t kMaxDealTries = uint64_t(1) << 26;
  // The first board.size() board cards fixed; the holes and the rest of the board around them.
  void deal_fixed(RngStream& rng, Deal& d, std::span<const Card> board) const;

  uint32_t infoset_class(uint32_t node, Deal& d) const {
    const PublicNode& n = pub_.nodes[node];
    if (n.aux == 0) return d.cls[n.actor];
    return bucket_of(d, n.actor, int(n.aux) - 1);
  }
  uint32_t chance_child(uint32_t, Deal&) const { return 0; }
  uint32_t bucket_of(Deal& d, int seat, int slot) const {
    const uint32_t bit = 1u << (3 * seat + slot);
    if (!(d.bucketed & bit)) {
      if (!((d.prepared >> slot) & 1)) {
        buckets_->prepare(slot, d.board.data(), d.bstate[size_t(slot)]);
        d.prepared = uint8_t(d.prepared | (1u << slot));
      }
      d.bucket[size_t(seat)][size_t(slot)] = buckets_->bucket(slot, d.hole[size_t(seat)], d.bstate[size_t(slot)]);
      d.bucketed |= bit;
    }
    return d.bucket[size_t(seat)][size_t(slot)];
  }
  // The seat's showdown rank on the dealt board (lazily).
  HandRank rank_of(Deal& d, int seat) const;

  double paid_at(uint32_t node, int seat) const;
  float prune_threshold(uint32_t node) const { return node < n_pre_ ? 0.f : prune_[node - n_pre_]; }
  const Blueprint* blueprint() const { return bp_; }
  const CardBucketing* buckets() const { return buckets_; }
  bool has_postflop() const { return bp_ != nullptr; }
  uint32_t preflop_nodes() const { return n_pre_; }
  int street_slot(uint32_t node) const { return node < n_pre_ ? -1 : int(post_street_[node - n_pre_]); }
  double utility(uint32_t node, int player, Deal& d) const;
  void utilities(uint32_t node, Deal& d, double* out) const;

  int32_t terminal_of(uint32_t node) const { return node < n_pre_ ? terminal_of_[node] : -1; }
  const std::vector<Terminal>& terminals() const { return terminals_; }
  const Terminal* multiway_terminal(uint32_t node) const {
    if (node < n_pre_ || node >= pub_.size()) return nullptr;
    const PublicNode& p = pub_.nodes[node];
    if (p.kind != NodeKind::kTerminal || !(p.aux & kPostTermN)) return nullptr;
    return &post_terms_n_[p.aux & ~kPostTermN];
  }

 private:
  bool try_holes(RngStream& rng, Deal& d, CardMask& used, CardMask fixed) const;
  void check_dealable() const;
  double seat_net(const Terminal& t, int p, Deal& d) const;
  double post_utility(uint32_t node, int p, Deal& d) const;
  void build_postflop();
  void set_hand(Deal& d, int seat, uint32_t id) const;

  struct PostTerm {
    uint16_t root = 0;
    uint8_t showdown = 0;
    uint8_t folder = 0;
    std::array<int64_t, 2> post{};
  };
  static constexpr uint32_t kPostTerm = 0x80000000u;
  static constexpr uint32_t kPostTermN = 0x40000000u;

  const rules::PreflopTree* tree_;
  GameSettings settings_;
  const PreflopClasses* classes_ = nullptr;
  int n_ = 0;
  int k_ = 2;
  bool full_ = true;
  PublicTree pub_;
  std::vector<Terminal> terminals_;
  std::vector<int32_t> terminal_of_;
  std::vector<std::array<double, kMaxSeats>> paid_;
  struct Alias {
    std::vector<uint32_t> id, alias;
    std::vector<double> prob;
  };
  std::vector<Alias> alias_;
  std::vector<double> flop_cdf_;
  const Blueprint* bp_ = nullptr;
  const CardBucketing* buckets_ = nullptr;
  uint32_t n_pre_ = 0;
  std::vector<PostTerm> post_terms_;
  std::vector<Terminal> post_terms_n_;
  std::vector<float> prune_;
  std::vector<uint8_t> post_street_;
  std::array<double, kMaxSeats> antes_{};
  double post_cap_ = 0;
};

}  // namespace gs::mccfr::variant
