// The preflop game for any variant (PL8): see variant_game.hpp. Settlement and postflop wiring are the NLHE game's
// (nlhe_game.cpp), copied with the card layer replaced; the K = 2 regression test pins the copy to the original.
#include "mccfr_engine/variant_game.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <string>

#include "gpusolver/hand_classes.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/range.hpp"

namespace gs::mccfr::variant {

namespace {

// Walker's alias table over the positive weights (the NLHE game's construction, u32 ids).
void build_alias(const std::vector<float>& w, std::vector<uint32_t>& id, std::vector<uint32_t>& alias,
                 std::vector<double>& prob) {
  id.clear();
  double total = 0;
  for (size_t c = 0; c < w.size(); ++c)
    if (w[c] > 0) {
      id.push_back(uint32_t(c));
      total += double(w[c]);
    }
  const size_t m = id.size();
  alias.assign(m, 0);
  prob.assign(m, 1.0);
  if (m == 0) return;
  std::vector<double> scaled(m);
  std::vector<size_t> small, large;
  for (size_t i = 0; i < m; ++i) {
    scaled[i] = double(w[id[i]]) * double(m) / total;
    (scaled[i] < 1.0 ? small : large).push_back(i);
  }
  while (!small.empty() && !large.empty()) {
    const size_t s = small.back(), l = large.back();
    small.pop_back();
    prob[s] = scaled[s];
    alias[s] = uint32_t(l);
    scaled[l] = scaled[l] + scaled[s] - 1.0;
    if (scaled[l] < 1.0) {
      large.pop_back();
      small.push_back(l);
    }
  }
  for (size_t i : large) prob[i] = 1.0;
  for (size_t i : small) prob[i] = 1.0;
}

HoleCards sorted_hand(const Card* c, int k) {
  HoleCards h;
  h.k = uint8_t(k);
  for (int i = 0; i < k; ++i) h.c[size_t(i)] = c[i];
  std::sort(h.c.begin(), h.c.begin() + k);
  return h;
}

}  // namespace

VariantGame::VariantGame(const rules::PreflopTree& tree, GameSettings settings)
    : tree_(&tree), settings_(std::move(settings)), n_(tree.seats()) {
  const GameVariant& v = settings_.variant;
  k_ = v.hole_cards;
  if (k_ != gs::hole_cards(v.variant) || v.preflop_classes != preflop_class_count(v.variant))
    throw std::invalid_argument("the game variant is inconsistent (use GameVariant::of)");
  if (tree.spot().variant != variant_name(v.variant))
    throw std::invalid_argument("the tree is a \"" + tree.spot().variant + "\" tree, the game plays \"" +
                                std::string(variant_name(v.variant)) + "\"");
  const BetLimit tree_limit =
      tree.spot().limit == rules::Limit::kPotLimit ? BetLimit::kPotLimit : BetLimit::kNoLimit;
  if (tree_limit != v.limit) throw std::invalid_argument("the tree's betting limit differs from the game variant's");
  const int n = n_;
  if (k_ * n + 5 > kNumCards) throw std::invalid_argument("more seats than one deck deals for this variant");
  classes_ = &preflop_classes(v.variant);
  n_pre_ = uint32_t(tree.size());
  if (bool(settings_.blueprint) != bool(settings_.buckets))
    throw std::invalid_argument("a blueprint needs both its postflop trees and its card buckets");
  if (settings_.blueprint && !settings_.blueprint->empty()) {
    bp_ = settings_.blueprint.get();
    buckets_ = settings_.buckets.get();
    if (bp_->preflop_nodes() != n_pre_) throw std::invalid_argument("the blueprint belongs to another tree");
    if (buckets_->hole_cards() != k_) throw std::invalid_argument("the card buckets are for another hand size");
    if (!(settings_.prune_c > 0)) throw std::invalid_argument("pruning.c must be positive");
  }
  if (std::string why = settings_.rake.validate(); !why.empty()) throw std::invalid_argument("rake: " + why);
  if (!settings_.weights.empty()) {
    if (settings_.weights.size() != size_t(n)) throw std::invalid_argument("one range per seat");
    const size_t hands = hand_count(v.variant);
    alias_.resize(size_t(n));
    for (int s = 0; s < n; ++s) {
      const auto& w = settings_.weights[size_t(s)];
      if (w.size() != hands) throw std::invalid_argument("range weights need one entry per hand of the variant");
      bool all_equal = true;
      for (size_t c = 0; c < w.size(); ++c) {
        if (!(w[c] >= 0) || !std::isfinite(w[c])) throw std::invalid_argument("range weights must be finite and non-negative");
        all_equal = all_equal && w[c] == w[0];
      }
      full_ = full_ && all_equal && w[0] > 0;
    }
    if (!full_ && v.variant == Variant::kPlo6)
      throw std::invalid_argument("PLO6 preflop games take full ranges only (pl8.md §7)");
    for (int s = 0; s < n; ++s) {
      Alias& a = alias_[size_t(s)];
      if (full_) break;
      build_alias(settings_.weights[size_t(s)], a.id, a.alias, a.prob);
      if (a.id.empty()) throw std::invalid_argument("seat " + std::to_string(s) + " has an empty range");
    }
    if (full_) alias_.clear();
    if (!full_) check_dealable();
    // The dense weights are needed only here (the alias tables keep what the deal uses): release them (PLO5: 10.4 MB,
    // PLO6: 81 MB per seat).
    std::vector<std::vector<float>>().swap(settings_.weights);
  }

  if (!settings_.flops.empty()) {
    double total = 0;
    for (const auto& f : settings_.flops) {
      if (f.cards[0] >= kNumCards || f.cards[1] >= kNumCards || f.cards[2] >= kNumCards)
        throw std::invalid_argument("a flop of the flop set needs three distinct cards");
      const CardMask m = card_bit(f.cards[0]) | card_bit(f.cards[1]) | card_bit(f.cards[2]);
      if (std::popcount(m) != 3) throw std::invalid_argument("a flop of the flop set needs three distinct cards");
      if (!(f.weight > 0) || !std::isfinite(f.weight)) throw std::invalid_argument("flop weights must be positive and finite");
      total += f.weight;
      flop_cdf_.push_back(total);
    }
    for (double& c : flop_cdf_) c /= total;
    flop_cdf_.back() = 1.0;
  }

  if (nlhe::eqr_needs(tree, bp_).leaves)
    throw std::invalid_argument("leaf_model eqr needs class equity tables; the variant game pays flop-root leaves "
                                "by the dealt board (leaf_model equity)");

  // Public tree: node ids equal the rules tree's.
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
      p.num_classes = v.preflop_classes;
    } else if (bp_ && bp_->root_of_pre(id) >= 0) {
      p.kind = NodeKind::kChance;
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

// The NLHE game's build_postflop (nlhe_game.cpp), with the bucket counts of the CardBucketing.
void VariantGame::build_postflop() {
  const Blueprint& bp = *bp_;
  const uint32_t all = (1u << n_) - 1;
  const uint32_t total = bp.total_nodes();
  pub_.nodes.reserve(total);
  prune_.assign(total - n_pre_, 0.f);
  post_street_.assign(total - n_pre_, 0);
  post_cap_ = settings_.rake.cap_for(n_, 2);
  const auto dead = tree_->dead();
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

void VariantGame::set_hand(Deal& d, int s, uint32_t id) const {
  d.hole[size_t(s)] = classes_->hand_of_id(id);
  d.cls[size_t(s)] = classes_->of_id(id);
}

bool VariantGame::try_holes(RngStream& rng, Deal& d, CardMask& used, CardMask fixed) const {
  used = fixed;
  bool ok = true;
  for (int s = 0; s < n_ && ok; ++s) {
    const Alias& a = alias_[size_t(s)];
    const uint32_t i = rng.below(uint32_t(a.id.size()));
    const uint32_t c = rng.uniform() < a.prob[i] ? a.id[i] : a.id[a.alias[i]];
    set_hand(d, s, c);
    const CardMask m = d.hole[size_t(s)].mask();
    if (used & m) ok = false;
    used |= m;
  }
  return ok;
}

void VariantGame::deal(RngStream& rng, Deal& d) const {
  if (!flop_cdf_.empty()) {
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
  d.prepared = 0;
  if (full_) {
    std::array<Card, kNumCards> deck;
    for (int c = 0; c < kNumCards; ++c) deck[size_t(c)] = Card(c);
    const int need = k_ * n + 5;
    for (int i = 0; i < need; ++i) {
      const int j = i + int(rng.below(uint32_t(kNumCards - i)));
      std::swap(deck[size_t(i)], deck[size_t(j)]);
    }
    for (int s = 0; s < n; ++s) {
      d.hole[size_t(s)] = sorted_hand(deck.data() + size_t(k_ * s), k_);
      d.cls[size_t(s)] = classes_->of(d.hole[size_t(s)]);
    }
    for (int b = 0; b < 5; ++b) d.board[size_t(b)] = deck[size_t(k_ * n + b)];
    return;
  }
  CardMask used = 0;
  uint64_t tries = 0;
  while (!try_holes(rng, d, used, 0))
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

void VariantGame::deal_fixed(RngStream& rng, Deal& d, std::span<const Card> board) const {
  const int n = n_;
  d.ranked = 0;
  d.board_ready = false;
  d.bucketed = 0;
  d.prepared = 0;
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
    const int need = k_ * n + 5 - int(board.size());
    for (int i = 0; i < need; ++i) {
      const int j = i + int(rng.below(uint32_t(m - i)));
      std::swap(rest[size_t(i)], rest[size_t(j)]);
    }
    for (int s = 0; s < n; ++s) {
      d.hole[size_t(s)] = sorted_hand(rest.data() + size_t(k_ * s), k_);
      d.cls[size_t(s)] = classes_->of(d.hole[size_t(s)]);
    }
    for (size_t b = board.size(); b < 5; ++b) d.board[b] = rest[size_t(k_ * n) + b - board.size()];
    return;
  }
  CardMask used = 0;
  uint64_t tries = 0;
  while (!try_holes(rng, d, used, fixed))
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

// Weighted ranges must deal together, and not so rarely that the rejection sampler stalls: first an exact search
// (hold'em: the NLHE game's gs::ranges_dealable; Omaha: gs::hands_dealable over the alias tables' hands, seats with
// every hand left out), then a deal in kTrialDeals trial deals.
void VariantGame::check_dealable() const {
  Dealable dealable = Dealable::kUnknown;
  if (settings_.variant.variant == Variant::kNlhe) {
    std::vector<std::array<float, kNumCombos>> w(static_cast<size_t>(n_));
    for (int s = 0; s < n_; ++s) std::copy(settings_.weights[size_t(s)].begin(), settings_.weights[size_t(s)].end(), w[size_t(s)].begin());
    dealable = ranges_dealable(w);
  } else {
    std::vector<std::vector<CardMask>> support;
    const size_t all = hand_count(settings_.variant.variant);
    for (const Alias& a : alias_) {
      if (a.id.size() == all) continue;
      std::vector<CardMask>& m = support.emplace_back();
      m.reserve(a.id.size());
      for (uint32_t id : a.id) m.push_back(colex_hand(id, k_).mask());
    }
    dealable = hands_dealable(support);
  }
  if (dealable == Dealable::kNo)
    throw std::invalid_argument(
        "the seats' ranges cannot be dealt together: every choice of one hand per seat "
        "shares a card (true card removal)");
  RngStream rng(0x6465616cULL, 0, 0, RngPurpose::kTraversal);
  Deal d;
  CardMask used = 0;
  for (uint64_t k = 0; k < kTrialDeals; ++k)
    if (try_holes(rng, d, used, 0)) return;
  throw std::invalid_argument(
      std::string("the seats' ranges almost never deal without a card conflict (none in ") +
      std::to_string(kTrialDeals) + " trial deals" +
      (dealable == Dealable::kUnknown ? "" : "; a deal exists, but the weights make it too rare to sample") + ")");
}

HandRank VariantGame::rank_of(Deal& d, int s) const {
  if (!((d.ranked >> s) & 1)) {
    const HoleCards& h = d.hole[size_t(s)];
    if (settings_.variant.exactly_two) {
      d.rank[size_t(s)] = evaluate_omaha(h.cards(), std::span<const Card>(d.board.data(), 5));
    } else {
      if (!d.board_ready) {
        d.eval = BoardEval(std::span<const Card>(d.board.data(), 5));
        d.board_ready = true;
      }
      d.rank[size_t(s)] = d.eval.rank(Hole{h.c[1], h.c[0]});
    }
    d.ranked |= 1u << s;
  }
  return d.rank[size_t(s)];
}

// nlhe::PreflopGame::seat_net (settle_pots' distribution for one seat on the prepared pots).
double VariantGame::seat_net(const Terminal& t, int p, Deal& d) const {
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
    const Chips odd = units % k;
    const Chips before = std::popcount(w & ((SeatMask{1} << p) - 1));
    if (before < odd) won += double(u);
    if (std::countr_zero(w) == p) won += double(below_unit);
    if (rtotal > 0) rake_paid += rtotal * (double(pot.amount) / double(pots.total)) / double(k);
  }
  return won - t.paid[size_t(p)] - rake_paid;
}

// nlhe::PreflopGame::post_utility.
double VariantGame::post_utility(uint32_t node, int p, Deal& d) const {
  const PublicNode& nd = pub_.nodes[node];
  if (nd.kind != NodeKind::kTerminal) return -paid_at(node, p);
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
  const double dead_money = double(root.pot - 2 * root.c_pre);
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
  const Chips u = tree_->spot().chip_unit;
  const Chips tot = Chips(std::llround(total));
  const Chips units = tot / u, below = tot % u;
  double won = double((units / 2) * u);
  if (p < other) won += double((units % 2) * u + below);
  return (x_me - m) + won - rake / 2 - paid;
}

double VariantGame::paid_at(uint32_t node, int seat) const {
  if (node < n_pre_) return paid_[node][size_t(seat)];
  const auto [r, at] = bp_->locate(node);
  const PostflopRoot& root = bp_->root(r);
  const double pre = paid_[size_t(root.pre)][size_t(seat)];
  const int k = root.player_of(seat);
  return k < 0 ? pre : pre + double(bp_->to_chips(bp_->mw_tree_of(r).node(at).commit[size_t(k)]));
}

double VariantGame::utility(uint32_t node, int p, Deal& d) const {
  if (node >= n_pre_) return post_utility(node, p, d);
  const int32_t ti = terminal_of_[node];
  if (ti < 0) return -paid_[node][size_t(p)];
  const Terminal& t = terminals_[size_t(ti)];
  if (!((uint32_t(t.live) >> p) & 1)) return -t.paid[size_t(p)];
  return seat_net(t, p, d);
}

void VariantGame::utilities(uint32_t node, Deal& d, double* out) const {
  for (int s = 0; s < n_; ++s) out[s] = utility(node, s, d);
}

}  // namespace gs::mccfr::variant
