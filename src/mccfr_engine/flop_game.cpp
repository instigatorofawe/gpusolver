// MC14: a standalone three-way postflop spot as a gs::mccfr Game: see flop_game.hpp.
#include "mccfr_engine/flop_game.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

#include "gpusolver/range.hpp"

namespace gs::mccfr::nlhe {

FlopGame::FlopGame(const spot::MultiwaySpot& spot, std::shared_ptr<const Bucketing> buckets, Classes classes)
    : spot_(spot), bucket_owner_(std::move(buckets)), buckets_(bucket_owner_.get()), classes_(classes) {
  if (classes_ == Classes::kBuckets && !buckets_) throw std::invalid_argument("FlopGame: buckets needed");
  if (buckets_) bucket_counts_ = buckets_->counts();
  init_game();
}

FlopGame::FlopGame(const spot::MultiwaySpot& spot, std::array<uint32_t, 3> bucket_counts, BucketFn bucket_fn)
    : spot_(spot), bucket_counts_(bucket_counts), bucket_fn_(std::move(bucket_fn)), classes_(Classes::kBuckets) {
  if (!bucket_fn_) throw std::invalid_argument("FlopGame: bucket lookup callback needed");
  init_game();
}

void FlopGame::init_game() {
  if (spot_.players != kPlayers) throw std::invalid_argument("FlopGame: a three-seat spot");
  if (classes_ == Classes::kCombos && spot_.board.size() != 5)
    throw std::invalid_argument("FlopGame: combo classes on a river spot only (perfect recall)");
  mt_ = std::make_unique<spot::MultiwayTree>(spot_.tree);
  rake_.rate = spot_.rake_pct / 100.0;
  rake_.cap = spot_.rake_cap ? *spot_.rake_cap / spot_.chip_unit : std::numeric_limits<double>::infinity();
  rake_.no_flop_no_drop = spot_.no_flop_no_drop;
  if (std::string why = rake_.validate(); !why.empty()) throw std::invalid_argument("rake: " + why);
  // Ranges without the board prefix.
  const CardMask bm = mask_of(spot_.board);
  for (int s = 0; s < kPlayers; ++s) {
    const auto& w = spot_.ranges[size_t(s)].weights();
    double run = 0;
    for (int c = 0; c < kNumCombos; ++c) {
      if (!(w[size_t(c)] > 0) || (combo_mask(c) & bm)) continue;
      combos_[size_t(s)].push_back(uint16_t(c));
      w_[size_t(s)].push_back(w[size_t(c)]);
      run += w[size_t(c)];
      cum_[size_t(s)].push_back(run);
    }
    if (combos_[size_t(s)].empty()) throw std::invalid_argument("FlopGame: seat " + std::to_string(s) + " has no combo");
  }
  check_dealable();
  // Public tree.
  const spot::MultiwayTree& mt = *mt_;
  const uint32_t all = (1u << kPlayers) - 1;
  street_.resize(mt.size());
  term_of_.assign(mt.size(), -1);
  for (uint32_t i = 0; i < mt.size(); ++i) {
    const spot::MwNode& tn = mt.node(i);
    street_[i] = uint8_t(street_index(tn.street));
    PublicNode p;
    p.exited = tn.folded;
    switch (tn.kind) {
      case gs::NodeKind::kDecision:
        p.kind = NodeKind::kDecision;
        p.average = AverageKind::kSwa;
        p.actor = tn.player;
        p.num_children = tn.num_children;
        p.num_classes = classes_ == Classes::kCombos ? uint32_t(kNumCombos) : bucket_counts_[street_[i]];
        break;
      case gs::NodeKind::kChance:
        p.kind = NodeKind::kChance;
        p.num_children = 1;
        break;
      default: {
        p.kind = NodeKind::kTerminal;
        PotInput in = pot_input(i);
        Term t;
        t.live = all & ~uint32_t(tn.folded);
        t.pots = build_pots(in);
        for (int s = 0; s < kPlayers; ++s) t.paid[size_t(s)] = double(tn.commit[size_t(s)]);
        t.raked = rake_.raked() && t.pots.total > 0;
        t.cap = rake_.cap_for(kPlayers, kPlayers);
        term_of_[i] = int32_t(terms_.size());
        terms_.push_back(t);
        break;
      }
    }
    pub_.add(p);
  }
  for (uint32_t i = 0; i < mt.size(); ++i) {
    const auto kids = mt.children(i);
    for (uint32_t a = 0; a < kids.size(); ++a) pub_.set_child(i, a, kids[a]);
  }
  pub_.validate(kPlayers);
}

PotInput FlopGame::pot_input(uint32_t node) const {
  const spot::MwNode& tn = mt_->node(node);
  if (tn.kind != gs::NodeKind::kFold && tn.kind != gs::NodeKind::kShowdown)
    throw std::invalid_argument("FlopGame::pot_input: not a terminal");
  PotInput in;
  in.num_seats = kPlayers;
  for (int s = 0; s < kPlayers; ++s) in.committed[size_t(s)] = tn.commit[size_t(s)];
  in.dead[0] = mt_->config().starting_pot;  // the pot at the root: dead money every pot winner shares
  in.folded = SeatMask(tn.folded);
  in.saw_flop = true;
  in.players_saw_flop = kPlayers;
  in.odd_chip_unit = odd_unit_;
  return in;
}

bool FlopGame::try_holes(RngStream& rng, Deal& d, CardMask& used) const {
  used = mask_of(spot_.board);
  for (int s = 0; s < kPlayers; ++s) {
    const auto& cum = cum_[size_t(s)];
    const double x = rng.uniform() * cum.back();
    size_t i = size_t(std::upper_bound(cum.begin(), cum.end(), x) - cum.begin());
    if (i >= cum.size()) i = cum.size() - 1;
    const uint16_t c = combos_[size_t(s)][i];
    if (combo_mask(c) & used) return false;
    used |= combo_mask(c);
    set_hole(d, s, c);
  }
  return true;
}

// As PreflopGame::check_dealable: no deal at all (ranges_dealable), or none in kTrialDeals trial deals (the weights
// make a deal too rare to sample: deal() would spin, then throw mid-run).
void FlopGame::check_dealable() const {
  std::array<std::array<float, kNumCombos>, kPlayers> w{};
  for (int s = 0; s < kPlayers; ++s)
    for (size_t i = 0; i < combos_[size_t(s)].size(); ++i) w[size_t(s)][combos_[size_t(s)][i]] = w_[size_t(s)][i];
  const Dealable dealable = ranges_dealable(std::span<const std::array<float, kNumCombos>>(w.data(), w.size()));
  if (dealable == Dealable::kNo)
    throw std::invalid_argument(
        "FlopGame: the seats' ranges cannot be dealt together with the board: every choice of one hand per seat "
        "shares a card");
  RngStream rng(0x6465616cULL, 0, 0, RngPurpose::kTraversal);
  Deal d{};
  CardMask used = 0;
  for (uint64_t k = 0; k < kTrialDeals; ++k)
    if (try_holes(rng, d, used)) return;
  throw std::invalid_argument(std::string("FlopGame: the seats' ranges almost never deal without a card conflict "
                                          "(none in ") +
                              std::to_string(kTrialDeals) + " trial deals)");
}

void FlopGame::deal(RngStream& rng, Deal& d) const {
  d.ranked = 0;
  d.bucketed = 0;
  const size_t nb = spot_.board.size();
  std::copy(spot_.board.begin(), spot_.board.end(), d.board.begin());
  for (uint64_t tries = 0;; ++tries) {
    if (tries > (uint64_t(1) << 26)) throw std::runtime_error("FlopGame: the ranges conflict on almost every deal");
    CardMask used = 0;
    if (!try_holes(rng, d, used)) continue;
    for (size_t k = nb; k < 5; ++k) {
      Card c;
      do {
        c = Card(rng.below(kNumCards));
      } while ((used >> c) & 1);
      used |= card_bit(c);
      d.board[k] = c;
    }
    return;
  }
}

HandRank FlopGame::rank_of(Deal& d, int s) const {
  if (!((d.ranked >> s) & 1)) {
    std::array<Card, 7> c{d.hole[size_t(s)].c1, d.hole[size_t(s)].c2};
    std::copy(d.board.begin(), d.board.end(), c.begin() + 2);
    d.rank[size_t(s)] = evaluate_hand(std::span<const Card>(c.data(), 7));
    d.ranked |= 1u << s;
  }
  return d.rank[size_t(s)];
}

// settle_pots' distribution for one seat (nlhe_game.cpp seat_net), relative to the root.
double FlopGame::utility(uint32_t node, int p, Deal& d) const {
  const int32_t ti = term_of_[node];
  if (ti < 0) return -paid_at(node, p);  // p folded above this node
  const Term& t = terms_[size_t(ti)];
  if (!((t.live >> p) & 1)) return -t.paid[size_t(p)];
  const Pots& pots = t.pots;
  const bool showdown = std::popcount(t.live) >= 2;
  const Chips u = odd_unit_;
  double won = double(pots.returned[size_t(p)]);
  double rake_paid = 0;
  const double rtotal = t.raked ? std::min(rake_.rate * double(pots.total), t.cap) : 0.0;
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

}  // namespace gs::mccfr::nlhe
