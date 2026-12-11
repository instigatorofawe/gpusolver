// The NLHE preflop game of nlhe_mccfr (MC6): see nlhe_game.hpp.
#include "mccfr_engine/nlhe_game.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <string>

#include "gpusolver/hand_classes.hpp"

namespace gs::mccfr::nlhe {

namespace {

constexpr int K = 169;

// Walker's alias table over the positive weights.
void build_alias(const std::array<float, kNumCombos>& w, std::vector<uint16_t>& combo, std::vector<uint16_t>& alias,
                 std::vector<double>& prob) {
  combo.clear();
  double total = 0;
  for (int c = 0; c < kNumCombos; ++c)
    if (w[size_t(c)] > 0) {
      combo.push_back(uint16_t(c));
      total += double(w[size_t(c)]);
    }
  const size_t m = combo.size();
  alias.assign(m, 0);
  prob.assign(m, 1.0);
  if (m == 0) return;
  std::vector<double> scaled(m);
  std::vector<size_t> small, large;
  for (size_t i = 0; i < m; ++i) {
    scaled[i] = double(w[combo[i]]) * double(m) / total;
    (scaled[i] < 1.0 ? small : large).push_back(i);
  }
  while (!small.empty() && !large.empty()) {
    const size_t s = small.back(), l = large.back();
    small.pop_back();
    prob[s] = scaled[s];
    alias[s] = uint16_t(l);
    scaled[l] = scaled[l] + scaled[s] - 1.0;
    if (scaled[l] < 1.0) {
      large.pop_back();
      small.push_back(l);
    }
  }
  for (size_t i : large) prob[i] = 1.0;
  for (size_t i : small) prob[i] = 1.0;
}

}  // namespace

std::shared_ptr<const LeafEquity> make_leaf_equity(const equity::HuClassTable& hu,
                                                   std::shared_ptr<const equity::ThreewayTable> three) {
  auto le = std::make_shared<LeafEquity>();
  le->eq2.resize(size_t(K) * K);
  for (int i = 0; i < K; ++i)
    for (int j = 0; j < K; ++j) le->eq2[size_t(i) * K + size_t(j)] = hu.equity(i, j);
  le->three = std::move(three);
  return le;
}

EqrNeeds eqr_needs(const rules::PreflopTree& tree, const Blueprint* bp) {
  EqrNeeds n;
  if (tree.spot().leaf.kind != rules::LeafKind::kEqr) return n;
  for (int32_t id = 0; id < int32_t(tree.size()); ++id) {
    const rules::Node& nd = tree.node(id);
    if (nd.kind != rules::NodeKind::kFlopRoot || (bp && bp->root_of_pre(id) >= 0)) continue;
    n.leaves = true;
    n.three_way = n.three_way || nd.live >= 3;  // the main pot of a three-way root has all three eligible
  }
  return n;
}

PreflopGame::PreflopGame(const rules::PreflopTree& tree, GameSettings settings)
    : tree_(&tree), settings_(std::move(settings)), n_(tree.seats()) {
  // PL8b (pl8.md §10.10): check_preflop accepts Omaha spots since the variant backend solves them; this game deals
  // 2-card hands over 169 classes, so an Omaha tree here (a dev tool's spot, say) is refused, not solved as hold'em.
  if (tree.spot().variant != "nlhe")
    throw std::invalid_argument("/game/variant: the hold'em preflop game deals 2-card hands; \"" + tree.spot().variant +
                                "\" spots solve on the variant game (nlhe_mccfr routes them there)");
  const int n = n_;
  n_pre_ = uint32_t(tree.size());
  if (bool(settings_.blueprint) != bool(settings_.buckets))
    throw std::invalid_argument("a blueprint needs both its postflop trees and its card buckets");
  if (settings_.blueprint && !settings_.blueprint->empty()) {
    bp_ = settings_.blueprint.get();
    buckets_ = settings_.buckets.get();
    if (bp_->preflop_nodes() != n_pre_) throw std::invalid_argument("the blueprint belongs to another tree");
    if (settings_.model != TerminalModel::kTrueGame)
      throw std::invalid_argument("a blueprint with postflop plays the true game (terminal_model true_game)");
    if (!(settings_.prune_c > 0)) throw std::invalid_argument("pruning.c must be positive");
  }
  if (std::string why = settings_.rake.validate(); !why.empty()) throw std::invalid_argument("rake: " + why);
  if (!settings_.weights.empty()) {
    if (settings_.weights.size() != size_t(n)) throw std::invalid_argument("one range per seat");
    alias_.resize(size_t(n));
    for (int s = 0; s < n; ++s) {
      const auto& w = settings_.weights[size_t(s)];
      bool all_equal = true;
      for (int c = 0; c < kNumCombos; ++c) {
        if (!(w[size_t(c)] >= 0) || !std::isfinite(w[size_t(c)]))
          throw std::invalid_argument("range weights must be finite and non-negative");
        all_equal = all_equal && w[size_t(c)] == w[0];
      }
      full_ = full_ && all_equal && w[0] > 0;
      Alias& a = alias_[size_t(s)];
      build_alias(w, a.combo, a.alias, a.prob);
      if (a.combo.empty()) throw std::invalid_argument("seat " + std::to_string(s) + " has an empty range");
    }
    if (!full_) check_dealable();
  }
  if (settings_.model == TerminalModel::kIndependentClasses) {
    if (n > 3) throw std::invalid_argument("terminal_model independent_classes needs 2 or 3 seats");
    if (settings_.rake.raked()) throw std::invalid_argument("terminal_model independent_classes is rake-free");
    const pushfold::ClassTables* t = settings_.tables;
    if (!t || t->classes != K || t->eq2.size() != size_t(K) * K)
      throw std::invalid_argument("terminal_model independent_classes needs the heads-up class tables");
    if (n == 3 && !t->has_threeway())
      throw std::invalid_argument("terminal_model independent_classes with 3 seats needs the three-way tables");
  }

  // MC11c: a restricted flop set.
  if (!settings_.flops.empty()) {
    if (settings_.hu_combo)
      throw std::invalid_argument("a restricted flop set needs dealt showdowns (hu_combo pays every board)");
    if (settings_.model != TerminalModel::kTrueGame)
      throw std::invalid_argument("a restricted flop set plays the true game (terminal_model true_game)");
    double total = 0;
    for (const auto& f : settings_.flops) {
      // Range-check before card_bit: a shift by 64 or more is undefined.
      if (f.cards[0] >= kNumCards || f.cards[1] >= kNumCards || f.cards[2] >= kNumCards)
        throw std::invalid_argument("a flop of the flop set needs three distinct cards");
      const CardMask m = card_bit(f.cards[0]) | card_bit(f.cards[1]) | card_bit(f.cards[2]);
      if (std::popcount(m) != 3) throw std::invalid_argument("a flop of the flop set needs three distinct cards");
      if (!(f.weight > 0) || !std::isfinite(f.weight))
        throw std::invalid_argument("flop weights must be positive and finite");
      total += f.weight;
      flop_cdf_.push_back(total);
    }
    for (double& c : flop_cdf_) c /= total;
    flop_cdf_.back() = 1.0;
  }

  // MC8: EQR leaves need their equities (the backend loads them; eqr_needs says which).
  const EqrNeeds eqr = eqr_needs(tree, bp_);
  if (eqr.leaves && !(settings_.leaf_unvalued && !settings_.leaf)) {
    if (!settings_.leaf || settings_.leaf->eq2.size() != size_t(K) * K)
      throw std::invalid_argument("leaf_model eqr needs the heads-up class equity table");
    if (eqr.three_way && !settings_.leaf->three)
      throw std::invalid_argument("leaf_model eqr with three-way flops needs the three-way equity table");
  }

  // Public tree: node ids equal the rules tree's (store order = tree/v2 order).
  const size_t N = tree.size();
  pub_.nodes.reserve(N);
  terminal_of_.assign(N, -1);
  paid_.resize(N);
  const auto dead = tree.dead();
  const uint32_t all = (1u << n) - 1;
  for (int32_t id = 0; id < int32_t(N); ++id) {
    const rules::Node& nd = tree.node(id);
    PublicNode p;
    p.exited = ~uint32_t(nd.live_mask) & all;
    const auto commit = tree.commit(id);
    for (int s = 0; s < n; ++s) paid_[size_t(id)][size_t(s)] = double(commit[size_t(s)] + dead[size_t(s)]);
    if (nd.kind == rules::NodeKind::kDecision) {
      p.kind = NodeKind::kDecision;
      p.average = AverageKind::kPass;
      p.actor = uint8_t(nd.actor);
      p.num_children = nd.num_edges;
      p.num_classes = K;
    } else if (bp_ && bp_->root_of_pre(id) >= 0) {
      p.kind = NodeKind::kChance;  // a flop root with postflop: its subtree's root is the only child
      p.num_children = 1;
    } else {
      p.kind = NodeKind::kTerminal;
      p.num_children = 0;
      Terminal t;
      t.node = id;
      t.kind = nd.kind;
      t.live = nd.live_mask;
      t.input.num_seats = n;
      for (int s = 0; s < n; ++s) {
        t.input.committed[size_t(s)] = commit[size_t(s)];
        t.input.dead[size_t(s)] = dead[size_t(s)];
        t.paid[size_t(s)] = double(commit[size_t(s)] + dead[size_t(s)]);
      }
      t.input.folded = SeatMask(~uint32_t(nd.live_mask) & all);
      t.input.saw_flop = nd.kind != rules::NodeKind::kFold;
      t.input.players_saw_flop = t.input.saw_flop ? std::popcount(uint32_t(nd.live_mask)) : 0;
      t.input.odd_chip_unit = tree.spot().chip_unit;
      t.pots = build_pots(t.input);
      const RakeRule& r = settings_.rake;
      t.raked = r.raked() && (t.input.saw_flop || !r.no_flop_no_drop) && t.pots.total > 0;
      t.cap = r.cap_for(n, t.input.players_saw_flop);
      if (eqr.leaves && nd.kind == rules::NodeKind::kFlopRoot) {
        if (std::popcount(uint32_t(nd.live_mask)) > rules::kEqrMaxPlayers)
          throw std::invalid_argument("EQR leaves need at most 3 live seats at a flop root (" + tree.path(id) + ")");
        t.eqr = true;
        t.factor = rules::eqr_factors_at(tree, id);
      }
      if (!t.eqr && settings_.hu_combo && n == 2 && settings_.model == TerminalModel::kTrueGame && t.input.saw_flop &&
          std::popcount(uint32_t(nd.live_mask)) == 2) {
        // Seat 0 wins / seat 1 wins / a split, from forced ranks on a throwaway deal.
        std::array<std::array<double, 2>, 3> u{};
        for (int o = 0; o < 3; ++o) {
          Deal fake{};
          fake.ranked = 3;
          fake.rank[0] = o == 1 ? 1 : 2;
          fake.rank[1] = o == 0 ? 1 : 2;
          for (int q = 0; q < 2; ++q) u[size_t(o)][size_t(q)] = seat_net(t, q, fake);
        }
        bool even = true;
        for (int q = 0; q < 2; ++q) even = even && 2 * u[2][size_t(q)] == u[0][size_t(q)] + u[1][size_t(q)];
        if (even) {
          t.expect = true;
          t.win = {u[0][0], u[1][1]};
          t.lose = {u[1][0], u[0][1]};
        }
      }
      p.aux = uint32_t(terminals_.size());
      terminal_of_[size_t(id)] = int32_t(terminals_.size());
      terminals_.push_back(t);
    }
    pub_.add(p);
  }
  for (int32_t id = 0; id < int32_t(N); ++id) {
    const auto edges = tree.edges(id);
    for (size_t a = 0; a < edges.size(); ++a) pub_.set_child(uint32_t(id), uint32_t(a), uint32_t(edges[a].child));
  }
  for (int s = 0; s < n; ++s) antes_[size_t(s)] = double(dead[size_t(s)]);
  if (bp_) build_postflop();
  pub_.validate(n);
}

void PreflopGame::build_postflop() {
  const Blueprint& bp = *bp_;
  const uint32_t all = (1u << n_) - 1;
  const uint32_t total = bp.total_nodes();
  pub_.nodes.reserve(total);
  prune_.assign(total - n_pre_, 0.f);
  post_street_.assign(total - n_pre_, 0);
  post_cap_ = settings_.rake.cap_for(n_, 2);
  const auto dead = tree_->dead();
  // The templates' amounts are engine units (blueprint.hpp): x u in chips, as the preflop tree's.
  const int64_t u = bp.chip_unit();
  for (int r = 0; r < int(bp.roots().size()); ++r) {
    const PostflopRoot& root = bp.root(r);
    const spot::MultiwayTree& mt = bp.mw_tree_of(r);
    const int np = root.players;
    if (pub_.size() != root.first) throw std::logic_error("blueprint numbering");
    pub_.set_child(uint32_t(root.pre), 0, root.first);
    uint32_t in_pot = 0;
    for (int k = 0; k < np; ++k) in_pot |= 1u << root.seat[size_t(k)];
    const uint32_t others = all & ~in_pot;
    // Template players' folds -> seats.
    auto folded_seats = [&](uint16_t folded) {
      uint32_t m = 0;
      for (int k = 0; k < np; ++k)
        if ((folded >> k) & 1) m |= 1u << root.seat[size_t(k)];
      return m;
    };
    for (uint32_t i = 0; i < mt.size(); ++i) {
      const spot::MwNode& tn = mt.node(i);
      const size_t j = root.first + i - n_pre_;
      post_street_[j] = uint8_t(street_index(tn.street));
      PublicNode p;
      // Heads-up: the seats outside the pot (as in MC10). Three-way: also the seats that folded postflop, at
      // every node below the fold (the hand goes on without them).
      p.exited = np == 2 ? others : others | folded_seats(tn.folded);
      switch (tn.kind) {
        case gs::NodeKind::kDecision: {
          const int slot = street_index(tn.street);
          p.kind = NodeKind::kDecision;
          p.average = AverageKind::kSwa;
          p.actor = root.seat[tn.player];
          p.num_children = tn.num_children;
          p.num_classes = buckets_->buckets(slot);
          p.aux = uint32_t(1 + slot);
          if (tn.street != Street::kRiver) {
            // C_I = -c x (pot + effective stack behind). Heads-up: eff - the larger commitment; three-way: the
            // second largest stack behind among the seats still in (what the largest can lose at most).
            int64_t behind = 0;
            if (np == 2) {
              behind = root.eff - u * std::max(tn.commit[0], tn.commit[1]);
            } else {
              int64_t first = 0;
              for (int k = 0; k < np; ++k) {
                if ((tn.folded >> k) & 1) continue;
                const int64_t rem = root.behind[size_t(k)] - u * tn.commit[size_t(k)];
                if (rem > first) {
                  behind = first;
                  first = rem;
                } else if (rem > behind) {
                  behind = rem;
                }
              }
            }
            const double delta = double(bp.pot_chips(r, i)) + double(std::max<int64_t>(behind, 0));
            prune_[j] = float(-settings_.prune_c * delta);
          }
          break;
        }
        case gs::NodeKind::kChance:
          p.kind = NodeKind::kChance;
          p.num_children = 1;
          break;
        default: {
          p.kind = NodeKind::kTerminal;
          if (np == 2) {
            PostTerm t;
            t.root = uint16_t(r);
            t.showdown = tn.kind == gs::NodeKind::kShowdown ? 1 : 0;
            t.folder = tn.kind == gs::NodeKind::kFold ? root.seat[tn.player] : 0;
            t.post = {u * tn.commit[0], u * tn.commit[1]};
            p.aux = kPostTerm | uint32_t(post_terms_.size());
            post_terms_.push_back(t);
            break;
          }
          // Three-way: a Terminal like a preflop one, from each seat's chips since the hand began.
          const auto pre_commit = tree_->commit(root.pre);
          Terminal t;
          t.node = int32_t(root.first + i);
          t.kind = tn.kind == gs::NodeKind::kFold ? rules::NodeKind::kFold : rules::NodeKind::kShowdown;
          const uint32_t gone = others | folded_seats(tn.folded);
          t.live = SeatMask(all & ~gone);
          t.input.num_seats = n_;
          for (int s = 0; s < n_; ++s) {
            const int k = root.player_of(s);
            t.input.committed[size_t(s)] = pre_commit[size_t(s)] + (k >= 0 ? u * tn.commit[size_t(k)] : 0);
            t.input.dead[size_t(s)] = dead[size_t(s)];
            t.paid[size_t(s)] = double(t.input.committed[size_t(s)] + dead[size_t(s)]);
          }
          t.input.folded = SeatMask(gone);
          t.input.saw_flop = true;
          t.input.players_saw_flop = np;
          t.input.odd_chip_unit = tree_->spot().chip_unit;
          t.pots = build_pots(t.input);
          const RakeRule& rr = settings_.rake;
          t.raked = rr.raked() && t.pots.total > 0;
          t.cap = rr.cap_for(n_, np);
          p.aux = kPostTermN | uint32_t(post_terms_n_.size());
          post_terms_n_.push_back(t);
          break;
        }
      }
      pub_.add(p);
    }
    for (uint32_t i = 0; i < mt.size(); ++i) {
      const auto kids = mt.children(i);
      for (uint32_t a = 0; a < kids.size(); ++a) pub_.set_child(root.first + i, a, root.first + kids[a]);
    }
  }
}

bool PreflopGame::try_holes(RngStream& rng, Deal& d, CardMask& used) const {
  used = 0;
  bool ok = true;
  for (int s = 0; s < n_ && ok; ++s) {
    const Alias& a = alias_[size_t(s)];
    const uint32_t i = rng.below(uint32_t(a.combo.size()));
    const uint16_t c = rng.uniform() < a.prob[i] ? a.combo[i] : a.combo[a.alias[i]];
    const CardMask m = combo_mask(c);
    if (used & m) ok = false;
    used |= m;
    d.hole[size_t(s)] = combo_hole(c);
    d.cls[size_t(s)] = uint8_t(hand_class_of_combo(c));
  }
  return ok;
}

void PreflopGame::deal(RngStream& rng, Deal& d) const {
  if (!flop_cdf_.empty()) {  // MC11c: the flop from the set first, the rest around it
    const double x = rng.uniform();
    size_t f = size_t(std::upper_bound(flop_cdf_.begin(), flop_cdf_.end(), x) - flop_cdf_.begin());
    f = std::min(f, flop_cdf_.size() - 1);
    deal_fixed(rng, d, std::span<const Card>(settings_.flops[f].cards.data(), 3));
    return;
  }
  const int n = n_;
  d.ranked = 0;
  d.board_ready = false;
  d.bucketed = 0;
  if (full_) {
    // Partial Fisher-Yates over one deck: 2N hole cards, then the board (exact for full, equal ranges).
    std::array<Card, kNumCards> deck;
    for (int c = 0; c < kNumCards; ++c) deck[size_t(c)] = Card(c);
    const int need = 2 * n + 5;
    for (int i = 0; i < need; ++i) {
      const int j = i + int(rng.below(uint32_t(kNumCards - i)));
      std::swap(deck[size_t(i)], deck[size_t(j)]);
    }
    for (int s = 0; s < n; ++s) {
      const Hole h = canonical_hole(Hole{deck[size_t(2 * s)], deck[size_t(2 * s + 1)]});
      d.hole[size_t(s)] = h;
      d.cls[size_t(s)] = uint8_t(hand_class_of(h));
    }
    for (int b = 0; b < 5; ++b) d.board[size_t(b)] = deck[size_t(2 * n + b)];
    return;
  }
  // Rejection: each seat's combo from its weights, the whole deal again on a conflict (exact for any
  // weights). The constructor made sure a deal exists and is not vanishingly rare; the cap is a backstop, so
  // a round can never spin forever.
  CardMask used = 0;
  uint64_t tries = 0;
  while (!try_holes(rng, d, used))
    if (++tries >= kMaxDealTries)
      throw std::runtime_error("the seats' ranges did not deal without a card conflict in " +
                               std::to_string(kMaxDealTries) + " tries");
  std::array<Card, kNumCards> rest;
  int m = 0;
  for (int c = 0; c < kNumCards; ++c)
    if (!((used >> c) & 1)) rest[size_t(m++)] = Card(c);
  for (int b = 0; b < 5; ++b) {
    const int j = b + int(rng.below(uint32_t(m - b)));
    std::swap(rest[size_t(b)], rest[size_t(j)]);
    d.board[size_t(b)] = rest[size_t(b)];
  }
}

bool PreflopGame::try_holes_avoiding(RngStream& rng, Deal& d, CardMask& used, CardMask fixed) const {
  used = fixed;
  bool ok = true;
  for (int s = 0; s < n_ && ok; ++s) {
    const Alias& a = alias_[size_t(s)];
    const uint32_t i = rng.below(uint32_t(a.combo.size()));
    const uint16_t c = rng.uniform() < a.prob[i] ? a.combo[i] : a.combo[a.alias[i]];
    const CardMask m = combo_mask(c);
    if (used & m) ok = false;
    used |= m;
    d.hole[size_t(s)] = combo_hole(c);
    d.cls[size_t(s)] = uint8_t(hand_class_of_combo(c));
  }
  return ok;
}

void PreflopGame::deal_fixed(RngStream& rng, Deal& d, std::span<const Card> board) const {
  const int n = n_;
  d.ranked = 0;
  d.board_ready = false;
  d.bucketed = 0;
  CardMask fixed = 0;
  for (size_t b = 0; b < board.size(); ++b) {
    d.board[b] = board[b];
    fixed |= card_bit(board[b]);
  }
  std::array<Card, kNumCards> rest;
  int m = 0;
  if (full_) {
    for (int c = 0; c < kNumCards; ++c)
      if (!((fixed >> c) & 1)) rest[size_t(m++)] = Card(c);
    const int need = 2 * n + 5 - int(board.size());
    for (int i = 0; i < need; ++i) {
      const int j = i + int(rng.below(uint32_t(m - i)));
      std::swap(rest[size_t(i)], rest[size_t(j)]);
    }
    for (int s = 0; s < n; ++s) {
      const Hole h = canonical_hole(Hole{rest[size_t(2 * s)], rest[size_t(2 * s + 1)]});
      d.hole[size_t(s)] = h;
      d.cls[size_t(s)] = uint8_t(hand_class_of(h));
    }
    for (size_t b = board.size(); b < 5; ++b) d.board[b] = rest[size_t(2 * n) + b - board.size()];
    return;
  }
  CardMask used = 0;
  uint64_t tries = 0;
  while (!try_holes_avoiding(rng, d, used, fixed))
    if (++tries >= kMaxDealTries)
      throw std::runtime_error("the seats' ranges did not deal around the board without a card conflict in " +
                               std::to_string(kMaxDealTries) + " tries");
  for (int c = 0; c < kNumCards; ++c)
    if (!((used >> c) & 1)) rest[size_t(m++)] = Card(c);
  for (size_t b = board.size(); b < 5; ++b) {
    const size_t i = b - board.size();
    const int j = int(i) + int(rng.below(uint32_t(m - int(i))));
    std::swap(rest[i], rest[size_t(j)]);
    d.board[b] = rest[i];
  }
}

// Weighted ranges: one hand per seat must be dealable from one deck (true card removal), and not so rarely
// that the rejection sampler stalls: an exact search (gs::ranges_dealable), then trial deals with a fixed
// stream. Refused: no deal exists, or none came out of kTrialDeals tries (acceptance below about 1e-5).
void PreflopGame::check_dealable() const {
  const Dealable dealable = ranges_dealable(settings_.weights);
  if (dealable == Dealable::kNo)
    throw std::invalid_argument(
        "the seats' ranges cannot be dealt together: every choice of one hand per seat "
        "shares a card (true card removal)");
  RngStream rng(0x6465616cULL, 0, 0, RngPurpose::kTraversal);
  Deal d;
  CardMask used = 0;
  for (uint64_t k = 0; k < kTrialDeals; ++k)
    if (try_holes(rng, d, used)) return;
  throw std::invalid_argument(
      std::string("the seats' ranges almost never deal without a card conflict (none in ") +
      std::to_string(kTrialDeals) + " trial deals" +
      (dealable == Dealable::kUnknown ? "" : "; a deal exists, but the weights make it too rare to sample") +
      ")");
}

void PreflopGame::prepare_board(Deal& d) const {
  if (d.board_ready) return;
  d.eval = BoardEval(std::span<const Card>(d.board.data(), 5));
  d.board_ready = true;
}

HandRank PreflopGame::rank_of(Deal& d, int s) const {
  if (!((d.ranked >> s) & 1)) {
    prepare_board(d);
    d.rank[size_t(s)] = d.eval.rank(d.hole[size_t(s)]);
    d.ranked |= 1u << s;
  }
  return d.rank[size_t(s)];
}

// settle_pots' distribution for one seat, on the prepared pots (src/core/showdown.cpp; tests check equality).
double PreflopGame::seat_net(const Terminal& t, int p, Deal& d) const {
  const Pots& pots = t.pots;
  const bool showdown = std::popcount(uint32_t(t.live)) >= 2;
  const Chips u = t.input.odd_chip_unit;
  double won = double(pots.returned[size_t(p)]);
  double rake_paid = 0;
  const double rtotal = t.raked ? std::min(settings_.rake.rate * double(pots.total), t.cap) : 0.0;
  for (int i = 0; i < pots.count; ++i) {
    const Pot& pot = pots.pots[size_t(i)];
    if (!((pot.eligible >> p) & 1)) continue;
    SeatMask w = pot.eligible;
    if (showdown) {
      HandRank best = 0;
      w = 0;
      for (SeatMask m = pot.eligible; m; m &= m - 1) {
        const int s = std::countr_zero(m);
        const HandRank r = rank_of(d, s);
        if (r > best) {
          best = r;
          w = 0;
        }
        if (r == best) w |= SeatMask{1} << s;
      }
    }
    if (!((w >> p) & 1)) continue;
    const Chips k = std::popcount(w);
    const Chips units = pot.amount / u, below_unit = pot.amount % u;
    won += double((units / k) * u);
    // The odd units go one each to the first winners in seat order.
    const Chips odd = units % k;
    const Chips before = std::popcount(w & ((SeatMask{1} << p) - 1));
    if (before < odd) won += double(u);
    if (std::countr_zero(w) == p) won += double(below_unit);
    if (rtotal > 0) rake_paid += rtotal * (double(pot.amount) / double(pots.total)) / double(k);
  }
  return won - t.paid[size_t(p)] - rake_paid;
}

// The chart convention: contested pots split by class equity (no board).
double PreflopGame::seat_net_classes(const Terminal& t, int p, const Deal& d) const {
  const pushfold::ClassTables& tb = *settings_.tables;
  const Pots& pots = t.pots;
  double won = double(pots.returned[size_t(p)]);
  for (int i = 0; i < pots.count; ++i) {
    const Pot& pot = pots.pots[size_t(i)];
    if (!((pot.eligible >> p) & 1)) continue;
    const int k = std::popcount(pot.eligible);
    double share = 1;
    if (k == 2) {
      const int o = std::countr_zero(pot.eligible & ~(SeatMask{1} << p));
      share = tb.eq2[size_t(d.cls[size_t(p)]) * K + d.cls[size_t(o)]];
    } else if (k == 3) {
      int o[2], j = 0;
      for (SeatMask m = pot.eligible & ~(SeatMask{1} << p); m; m &= m - 1) o[j++] = std::countr_zero(m);
      const size_t idx = (size_t(d.cls[size_t(p)]) * K + d.cls[size_t(o[0])]) * K + d.cls[size_t(o[1])];
      share = tb.s3[idx] / tb.w3[idx];
    }
    won += share * double(pot.amount);
  }
  return won - t.paid[size_t(p)];
}

// MC8: an EQR leaf (nlhe_game.hpp). Each contested pot is split by rules::eqr_split over its eligible seats in seat
// order (the same order for every seat, so the shares of a pot sum to 1); rake in proportion to the pot chips won.
double PreflopGame::seat_net_eqr(const Terminal& t, int p, const Deal& d) const {
  if (!settings_.leaf) throw std::logic_error("EQR leaf without its equities (GameSettings::leaf_unvalued)");
  const LeafEquity& le = *settings_.leaf;
  const Pots& pots = t.pots;
  double from_pots = 0;
  for (int i = 0; i < pots.count; ++i) {
    const Pot& pot = pots.pots[size_t(i)];
    if (!((pot.eligible >> p) & 1) || pot.amount == 0) continue;
    int seat[rules::kEqrMaxPlayers], k = 0;
    for (SeatMask m = pot.eligible; m && k < rules::kEqrMaxPlayers; m &= m - 1) seat[k++] = std::countr_zero(m);
    double share = 1;
    if (k >= 2) {
      double f[rules::kEqrMaxPlayers], e[rules::kEqrMaxPlayers], sh[rules::kEqrMaxPlayers];
      int me = 0;
      for (int j = 0; j < k; ++j) {
        f[j] = t.factor[size_t(seat[j])];
        if (seat[j] == p) me = j;
      }
      const int c0 = d.cls[size_t(seat[0])], c1 = d.cls[size_t(seat[1])];
      if (k == 2) {
        e[0] = le.eq2[size_t(c0) * K + size_t(c1)];
        e[1] = 1.0 - e[0];
      } else {
        // ThreewayTable::share once for the three seats: one colex slot, each class's position in it (equal
        // classes share a position and, by symmetry, a share).
        const int c2 = d.cls[size_t(seat[2])];
        const uint32_t idx = equity::colex_index(c0, c1, c2);
        const std::array<int, 3> sorted = equity::colex_triple(idx);
        const std::array<double, 3>& sh3 = le.three->shares[idx];
        const int cs[3] = {c0, c1, c2};
        for (int j = 0; j < 3; ++j) e[j] = sh3[size_t(sorted[0] == cs[j] ? 0 : sorted[1] == cs[j] ? 1 : 2)];
      }
      rules::eqr_split(k, f, e, sh);
      share = sh[me];
    }
    from_pots += share * double(pot.amount);
  }
  double rake = 0;
  if (t.raked && pots.total > 0)
    rake = std::min(settings_.rake.rate * double(pots.total), t.cap) * from_pots / double(pots.total);
  return double(pots.returned[size_t(p)]) + from_pots - t.paid[size_t(p)] - rake;
}

// A heads-up postflop terminal, settled as gs::settle_pots settles it (tests check equality): one pot of the
// preflop dead money (antes, folded seats' chips) plus the matched chips of the two live seats, uncalled chips
// returned, the winner (or both, split, odd units to the first seat in seat order) pays the rake.
double PreflopGame::post_utility(uint32_t node, int p, Deal& d) const {
  const PublicNode& nd = pub_.nodes[node];
  if (nd.kind != NodeKind::kTerminal) return -paid_at(node, p);  // p has left the hand (before or after the flop)
  if (nd.aux & kPostTermN) {
    const Terminal& t = post_terms_n_[nd.aux & ~kPostTermN];
    if (!((uint32_t(t.live) >> p) & 1)) return -t.paid[size_t(p)];
    return seat_net(t, p, d);
  }
  const PostTerm& t = post_terms_[nd.aux & ~kPostTerm];
  const PostflopRoot& root = bp_->root(t.root);
  if (p != root.oop && p != root.ip) return -paid_[size_t(root.pre)][size_t(p)];
  const int me = p == root.oop ? 0 : 1;
  const int other = root.oop + root.ip - p;
  const double x_me = double(root.c_pre + t.post[size_t(me)]), x_ot = double(root.c_pre + t.post[size_t(1 - me)]);
  const double m = std::min(x_me, x_ot);
  const double dead_money = double(root.pot - 2 * root.c_pre);  // antes and the folded seats' chips
  const double total = dead_money + 2 * m;
  const double rake = settings_.rake.raked() && total > 0 ? std::min(settings_.rake.rate * total, post_cap_) : 0.0;
  const double paid = x_me + antes_[size_t(p)];
  if (!t.showdown) {
    if (t.folder == p) return -paid;
    return (x_me - m) + total - rake - paid;
  }
  const HandRank a = rank_of(d, p), b = rank_of(d, other);
  if (a < b) return -paid;
  if (a > b) return (x_me - m) + total - rake - paid;
  // A split: whole chip units each, the odd unit and anything below a unit to the first seat in seat order.
  const Chips u = tree_->spot().chip_unit;
  const Chips tot = Chips(std::llround(total));
  const Chips units = tot / u, below = tot % u;
  double won = double((units / 2) * u);
  if (p < other) won += double((units % 2) * u + below);
  return (x_me - m) + won - rake / 2 - paid;
}

double PreflopGame::paid_at(uint32_t node, int seat) const {
  if (node < n_pre_) return paid_[node][size_t(seat)];
  const auto [r, at] = bp_->locate(node);
  const PostflopRoot& root = bp_->root(r);
  const double pre = paid_[size_t(root.pre)][size_t(seat)];
  const int k = root.player_of(seat);
  return k < 0 ? pre : pre + double(bp_->to_chips(bp_->mw_tree_of(r).node(at).commit[size_t(k)]));
}

double PreflopGame::utility(uint32_t node, int p, Deal& d) const {
  if (node >= n_pre_) return post_utility(node, p, d);
  const int32_t ti = terminal_of_[node];
  if (ti < 0) return -paid_[node][size_t(p)];  // folded at a decision node: what it put in is lost
  const Terminal& t = terminals_[size_t(ti)];
  if (!((uint32_t(t.live) >> p) & 1)) return -t.paid[size_t(p)];  // folded: never eligible, pays no rake
  if (t.eqr) return seat_net_eqr(t, p, d);
  if (settings_.model == TerminalModel::kIndependentClasses && t.kind != rules::NodeKind::kFold)
    return seat_net_classes(t, p, d);
  if (t.expect) {
    const double eq = settings_.hu_combo->equity(combo_index(d.hole[size_t(p)]), combo_index(d.hole[size_t(1 - p)]));
    return t.lose[size_t(p)] + eq * (t.win[size_t(p)] - t.lose[size_t(p)]);
  }
  return seat_net(t, p, d);
}

void PreflopGame::utilities(uint32_t node, Deal& d, double* out) const {
  for (int s = 0; s < n_; ++s) out[s] = utility(node, s, d);
}

}  // namespace gs::mccfr::nlhe
