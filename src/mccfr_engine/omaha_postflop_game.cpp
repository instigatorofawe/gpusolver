// K-card standalone postflop gs::mccfr Game and blueprint postflop policy lifters (PL10c).
#include "mccfr_engine/omaha_postflop_game.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "gpusolver/hand_eval.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/omaha_terminal.hpp"

namespace gs::mccfr::variant {

namespace {

uint64_t pack_board_key(std::span<const Card> board) {
  uint64_t key = uint64_t(board.size());
  for (Card c : board) key = (key << 6) | uint64_t(c);
  return key;
}

uint64_t next_bp_provider_serial() {
  static std::atomic<uint64_t> n{0};
  return ++n;
}

}  // namespace

OmahaPostflopGame::OmahaPostflopGame(const ActionTree& at, std::vector<Card> board, std::array<HandSet, 2> hands,
                                     Variant variant, std::shared_ptr<const CardBucketing> buckets)
    : variant_(variant),
      exactly_two_(variant_info(variant).exactly_two),
      buckets_(std::move(buckets)),
      hands_(std::move(hands)),
      root_board_(std::move(board)) {
  const int K = hole_cards(variant);
  const TreeConfig& cfg = at.config();
  root_cards_ = int(root_board_.size());
  if (root_cards_ != 3 + street_index(cfg.initial_street))
    throw std::invalid_argument("OmahaPostflopGame: board size does not match tree initial street");
  if (buckets_ && buckets_->hole_cards() != K)
    throw std::invalid_argument("OmahaPostflopGame: bucketing hole_cards mismatch");

  root_mask_ = 0;
  for (Card c : root_board_) {
    if (c >= kNumCards || (root_mask_ & card_bit(c))) throw std::invalid_argument("OmahaPostflopGame: bad board");
    root_mask_ |= card_bit(c);
  }
  for (int p = 0; p < 2; ++p) {
    const HandSet& h = hands_[size_t(p)];
    if (h.k != K || h.size() == 0) throw std::invalid_argument("OmahaPostflopGame: invalid hand set");
    cum_[size_t(p)].resize(size_t(h.size()));
    double s = 0.0;
    for (int i = 0; i < h.size(); ++i) {
      if (h.masks[size_t(i)] & root_mask_) throw std::invalid_argument("OmahaPostflopGame: hand touches board");
      s += double(h.weights[size_t(i)]);
      cum_[size_t(p)][size_t(i)] = s;
    }
  }

  // Exact num_combinations via SubsetIndex (works cleanly up to 211k hands!).
  {
    const SubsetIndex ix(hands_[0], hands_[1], /*with_ids16=*/false);
    const int M = ix.per_hand();
    std::vector<double> bins(ix.num_bins(), 0.0);
    double total = 0.0;
    for (int j = 0; j < hands_[1].size(); ++j) {
      const double w = hands_[1].weights[size_t(j)];
      total += w;
      const uint32_t* id = ix.ids(1, j);
      for (int m = 0; m < M; ++m) bins[id[m]] += w;
    }
    double ncomb = 0.0;
    for (int i = 0; i < hands_[0].size(); ++i) {
      double acc = total;
      const uint32_t* id = ix.ids(0, i);
      for (int m = 0; m < M; ++m) acc += (std::popcount(ix.bin_mask(id[m])) & 1 ? -1.0 : 1.0) * bins[id[m]];
      const int32_t sj = ix.same_hand(0, i);
      if (sj >= 0) acc += (K & 1 ? -1.0 : 1.0) * double(hands_[1].weights[size_t(sj)]);
      ncomb += double(hands_[0].weights[size_t(i)]) * acc;
    }
    num_combinations_ = ncomb;
    if (!(num_combinations_ > 0.0)) throw std::invalid_argument("OmahaPostflopGame: no compatible hand pair");
  }

  const Street s0 = cfg.initial_street;
  deal_turn_ = (s0 == Street::kFlop);
  deal_river_ = (s0 != Street::kRiver);

  // Precompute river ranks on fixed river root for blazing-fast ES traversals.
  if (s0 == Street::kRiver) {
    const std::span<const Card> bspan(root_board_.data(), 5);
    if (exactly_two_) {
      const OmahaBoardEval ev(bspan);
      for (int p = 0; p < 2; ++p) {
        river_ranks_[size_t(p)].resize(size_t(hands_[size_t(p)].size()));
        ev.rank_list(hands_[size_t(p)].cards, river_ranks_[size_t(p)]);
      }
    } else {
      const BoardEval ev(bspan);
      for (int p = 0; p < 2; ++p) {
        river_ranks_[size_t(p)].resize(size_t(hands_[size_t(p)].size()));
        for (int i = 0; i < hands_[size_t(p)].size(); ++i) {
          const HoleCards& h = hands_[size_t(p)].cards[size_t(i)];
          river_ranks_[size_t(p)][size_t(i)] = ev.rank_or_none(Hole{h.c[0], h.c[1]});
        }
      }
    }
  }

  // Terminal payoffs in chips (OmahaSolver / HuPostflopGame convention).
  terminals_.assign(at.size(), {});
  for (uint32_t i = 0; i < at.size(); ++i) {
    const TreeNode& n = at.node(i);
    if (!at.is_terminal(i)) continue;
    Terminal& t = terminals_[i];
    t.fold = (n.kind == gs::NodeKind::kFold);
    t.folder = n.player;
    const int matched = t.fold ? n.commit[n.player] : n.commit[0];
    const double pot = double(cfg.starting_pot + 2 * matched);
    const double half = 0.5 * pot;
    const double rake = cfg.raked() ? cfg.rake_of(pot) : 0.0;
    t.win = half - rake;
    t.lose = -half;
    t.tie = -0.5 * rake;
  }

  if (buckets_) {
    // Bucketed mode: template PublicTree (chance nodes have 1 child, decisions keyed by bucket).
    pub_of_tmpl_.assign(at.size(), UINT32_MAX);
    struct Item {
      uint32_t tmpl;
      uint32_t parent;
      uint32_t slot;
    };
    std::vector<Item> stack{{0u, UINT32_MAX, 0u}};
    while (!stack.empty()) {
      const Item it = stack.back();
      stack.pop_back();
      const TreeNode& n = at.node(it.tmpl);
      const auto kids = at.children(it.tmpl);
      PublicNode pn;
      switch (n.kind) {
        case gs::NodeKind::kDecision: {
          const int slot = street_index(n.street);
          pn.kind = mccfr::NodeKind::kDecision;
          pn.average = AverageKind::kSwa;
          pn.actor = n.player;
          pn.num_children = uint32_t(kids.size());
          pn.num_classes = buckets_->buckets(slot);
          pn.aux = uint32_t(slot + 1);
          break;
        }
        case gs::NodeKind::kChance:
          pn.kind = mccfr::NodeKind::kChance;
          pn.num_children = 1;
          pn.aux = 0;
          break;
        default:
          pn.kind = mccfr::NodeKind::kTerminal;
          pn.aux = it.tmpl;
          break;
      }
      const uint32_t id = pub_.add(pn);
      pub_of_tmpl_[it.tmpl] = id;
      refs_.push_back({it.tmpl, 0});
      if (it.parent != UINT32_MAX) pub_.set_child(it.parent, it.slot, id);
      if (n.kind == gs::NodeKind::kDecision) {
        decisions_.push_back(id);
        infoset_actions_ += uint64_t(pn.num_children) * pn.num_classes;
        for (size_t a = kids.size(); a-- > 0;) stack.push_back({kids[a], id, uint32_t(a)});
      } else if (n.kind == gs::NodeKind::kChance) {
        stack.push_back({kids[0], id, 0u});
      }
    }
    std::sort(decisions_.begin(), decisions_.end());
    pub_.validate(2);
    return;
  }

  // Lossless mode: enumerate all boards identically to OmahaSolver and instantiate (node, board) PublicTree.
  const int si0 = street_index(s0);
  std::array<std::vector<uint32_t>, kNumStreets> child_begin;
  {
    BoardInstance bi;
    for (int i = 0; i < root_cards_; ++i) bi.cards[size_t(i)] = root_board_[size_t(i)];
    bi.num_cards = uint8_t(root_cards_);
    boards_[size_t(si0)].push_back(bi);
  }
  for (int s = si0; s + 1 < kNumStreets; ++s) {
    auto& cb = child_begin[size_t(s)];
    cb.assign(1, 0);
    for (size_t b = 0; b < boards_[size_t(s)].size(); ++b) {
      const BoardInstance& pb = boards_[size_t(s)][b];
      CardMask m = 0;
      for (int i = 0; i < pb.num_cards; ++i) m |= card_bit(pb.cards[size_t(i)]);
      for (int c = 0; c < kNumCards; ++c) {
        if (m & card_bit(Card(c))) continue;
        BoardInstance ch = pb;
        ch.cards[pb.num_cards] = Card(c);
        ch.num_cards = uint8_t(pb.num_cards + 1);
        ch.parent = int32_t(b);
        boards_[size_t(s + 1)].push_back(ch);
      }
      cb.push_back(uint32_t(boards_[size_t(s + 1)].size()));
    }
  }

  struct Item {
    uint32_t tmpl;
    int32_t board;
    uint32_t parent;
    uint32_t slot;
  };
  std::vector<Item> stack{{0u, 0, UINT32_MAX, 0u}};
  while (!stack.empty()) {
    const Item it = stack.back();
    stack.pop_back();
    const TreeNode& n = at.node(it.tmpl);
    const auto kids = at.children(it.tmpl);
    PublicNode pn;
    switch (n.kind) {
      case gs::NodeKind::kDecision:
        pn.kind = mccfr::NodeKind::kDecision;
        pn.average = AverageKind::kSwa;
        pn.actor = n.player;
        pn.num_children = uint32_t(kids.size());
        pn.num_classes = uint32_t(hands_[n.player].size());
        break;
      case gs::NodeKind::kChance: {
        const auto& cb = child_begin[size_t(street_index(n.street))];
        const int c0 = int(cb[size_t(it.board)]), c1 = int(cb[size_t(it.board) + 1]);
        pn.kind = mccfr::NodeKind::kChance;
        pn.num_children = uint32_t(c1 - c0);
        pn.reserved = (n.street == Street::kTurn) ? 1 : 0;
        pn.aux = uint32_t(chance_index_.size() / kNumCards);
        chance_index_.resize(chance_index_.size() + kNumCards, 0xFF);
        break;
      }
      default:
        pn.kind = mccfr::NodeKind::kTerminal;
        pn.aux = it.tmpl;
        break;
    }
    const uint32_t id = pub_.add(pn);
    refs_.push_back({it.tmpl, it.board});
    if (it.parent != UINT32_MAX) pub_.set_child(it.parent, it.slot, id);
    if (n.kind == gs::NodeKind::kDecision) {
      decisions_.push_back(id);
      infoset_actions_ += uint64_t(pn.num_children) * pn.num_classes;
      for (size_t a = kids.size(); a-- > 0;) stack.push_back({kids[a], it.board, id, uint32_t(a)});
    } else if (n.kind == gs::NodeKind::kChance) {
      const Street next = Street(street_index(n.street) + 1);
      const auto& cb = child_begin[size_t(street_index(n.street))];
      const int c0 = int(cb[size_t(it.board)]), c1 = int(cb[size_t(it.board) + 1]);
      uint8_t* idx = chance_index_.data() + size_t(pn.aux) * kNumCards;
      for (int cbi = c0; cbi < c1; ++cbi) {
        const BoardInstance& bi = boards_[size_t(street_index(next))][size_t(cbi)];
        idx[bi.cards[bi.num_cards - 1]] = uint8_t(cbi - c0);
      }
      for (int cbi = c1; cbi-- > c0;) stack.push_back({kids[0], cbi, id, uint32_t(cbi - c0)});
    }
  }
  std::sort(decisions_.begin(), decisions_.end());
  pub_.validate(2);
}

void OmahaPostflopGame::deal(RngStream& rng, Deal& d) const {
  for (;;) {
    for (int p = 0; p < 2; ++p) {
      const auto& c = cum_[size_t(p)];
      const double u = rng.uniform() * c.back();
      d.hand[size_t(p)] = uint32_t(
          std::min<size_t>(size_t(std::upper_bound(c.begin(), c.end(), u) - c.begin()), c.size() - 1));
    }
    if (!(hands_[0].masks[d.hand[0]] & hands_[1].masks[d.hand[1]])) break;
  }
  for (int i = 0; i < root_cards_; ++i) d.board[size_t(i)] = root_board_[size_t(i)];
  CardMask used = root_mask_ | hands_[0].masks[d.hand[0]] | hands_[1].masks[d.hand[1]];
  auto draw = [&] {
    for (;;) {
      const Card c = Card(rng.below(kNumCards));
      if (!(used & card_bit(c))) {
        used |= card_bit(c);
        return c;
      }
    }
  };
  if (deal_turn_) d.board[3] = draw();
  if (deal_river_) d.board[4] = draw();
  d.result = 2;
  d.bucketed = 0;
  d.prepared = 0;
}

uint32_t OmahaPostflopGame::infoset_class(uint32_t node, Deal& d) const {
  const PublicNode& n = pub_.nodes[node];
  if (!buckets_) return d.hand[n.actor];
  const int slot = int(n.aux) - 1;
  const uint32_t bit = 1u << (3 * int(n.actor) + slot);
  if (!(d.bucketed & bit)) {
    if (!((d.prepared >> slot) & 1)) {
      buckets_->prepare(slot, d.board.data(), d.bstate[size_t(slot)]);
      d.prepared = uint8_t(d.prepared | (1u << slot));
    }
    d.bucket[n.actor][size_t(slot)] =
        buckets_->bucket(slot, hands_[n.actor].cards[d.hand[n.actor]], d.bstate[size_t(slot)]);
    d.bucketed |= bit;
  }
  return d.bucket[n.actor][size_t(slot)];
}

uint32_t OmahaPostflopGame::chance_child(uint32_t node, Deal& d) const {
  if (buckets_) return 0;
  const PublicNode& n = pub_.nodes[node];
  const Card c = n.reserved ? d.board[4] : d.board[3];
  return chance_index_[size_t(n.aux) * kNumCards + size_t(c)];
}

int8_t OmahaPostflopGame::showdown(Deal& d) const {
  if (d.result != 2) return d.result;
  HandRank r0 = 0, r1 = 0;
  if (!deal_river_) {
    r0 = river_ranks_[0][d.hand[0]];
    r1 = river_ranks_[1][d.hand[1]];
  } else if (exactly_two_) {
    const std::span<const Card> b(d.board.data(), 5);
    r0 = evaluate_omaha(hands_[0].cards[d.hand[0]].cards(), b);
    r1 = evaluate_omaha(hands_[1].cards[d.hand[1]].cards(), b);
  } else {
    const BoardEval ev(std::span<const Card>(d.board.data(), 5));
    const HoleCards& h0 = hands_[0].cards[d.hand[0]];
    const HoleCards& h1 = hands_[1].cards[d.hand[1]];
    r0 = ev.rank_or_none(Hole{h0.c[0], h0.c[1]});
    r1 = ev.rank_or_none(Hole{h1.c[0], h1.c[1]});
  }
  d.result = int8_t(r0 > r1 ? 1 : (r0 < r1 ? -1 : 0));
  return d.result;
}

double OmahaPostflopGame::utility(uint32_t node, int player, Deal& d) const {
  const Terminal& t = terminals_[pub_.nodes[node].aux];
  if (t.fold) return player == t.folder ? t.lose : t.win;
  const int8_t r = showdown(d);
  if (r == 0) return t.tie;
  return (r > 0) == (player == 0) ? t.win : t.lose;
}

OmahaStrategyProvider OmahaPostflopGame::make_strategy_provider_from(const StrategyFn& fn) const {
  if (!buckets_) {
    // Lossless: pre-extract all normalized rows per (template_node, packed_board_key) -> flat float slice.
    struct LosslessState {
      std::unordered_map<uint64_t, size_t> key_to_off;
      std::vector<float> rows;
      std::unordered_map<uint64_t, uint32_t> key_to_k;
      std::array<int, 2> nh{};
    };
    auto st = std::make_shared<LosslessState>();
    st->nh = {hands_[0].size(), hands_[1].size()};
    st->key_to_off.reserve(decisions_.size() * 2 + 1);
    st->key_to_k.reserve(decisions_.size() * 2 + 1);
    std::vector<int> pub_street(pub_.size(), street_index(deal_turn_ ? Street::kFlop
                                                                     : (deal_river_ ? Street::kTurn : Street::kRiver)));
    {
      std::vector<uint32_t> stack{0u};
      while (!stack.empty()) {
        const uint32_t u = stack.back();
        stack.pop_back();
        const PublicNode& pn = pub_.nodes[u];
        const int next_s = pub_street[u] + (pn.kind == mccfr::NodeKind::kChance ? 1 : 0);
        for (uint32_t c : pub_.child_ids(u)) {
          pub_street[c] = next_s;
          stack.push_back(c);
        }
      }
    }
    double sigma[kMaxActions];
    for (uint32_t pid : decisions_) {
      const NodeRef ref = refs_[pid];
      const PublicNode& pn = pub_.nodes[pid];
      const uint32_t k = pn.num_children;
      const uint32_t nh = pn.num_classes;
      const BoardInstance& bi = boards_[size_t(pub_street[pid])][size_t(ref.board)];
      const uint64_t bkey = pack_board_key({bi.cards.data(), size_t(bi.num_cards)});
      const uint64_t full_key = (uint64_t(ref.node) << 36) ^ bkey;
      const size_t base = st->rows.size();
      st->rows.resize(base + size_t(k) * size_t(nh));
      for (uint32_t i = 0; i < nh; ++i) {
        fn(pid, i, sigma);
        for (uint32_t a = 0; a < k; ++a) st->rows[base + size_t(a) * size_t(nh) + size_t(i)] = float(sigma[a]);
      }
      st->key_to_off.emplace(full_key, base);
      st->key_to_k.emplace(full_key, k);
    }
    return [st](uint32_t node, std::span<const Card> board, int actor, float* out) {
      const uint64_t full_key = (uint64_t(node) << 36) ^ pack_board_key(board);
      const auto it = st->key_to_off.find(full_key);
      if (it == st->key_to_off.end())
        throw std::out_of_range("OmahaPostflopGame::make_strategy_provider: unknown (node, board)");
      const uint32_t k = st->key_to_k.at(full_key);
      const int nh = st->nh[size_t(actor)];
      std::copy_n(st->rows.data() + it->second, size_t(k) * size_t(nh), out);
    };
  }

  // Bucketed: pre-extract normalized float table per (template_node, bucket, action) + thread-local board cache.
  struct BucketedState {
    uint64_t serial = 0;
    std::shared_ptr<const CardBucketing> buckets;
    std::array<HandSet, 2> hands;
    bool same_hands = false;
    std::vector<uint32_t> pub_of_tmpl;
    std::vector<size_t> base;
    std::vector<uint8_t> actions;
    std::vector<uint32_t> nbuckets;
    std::vector<int> slot_of;
    std::vector<float> probs;
  };
  auto st = std::make_shared<BucketedState>();
  st->serial = next_bp_provider_serial();
  st->buckets = buckets_;
  st->hands = hands_;
  st->same_hands = (hands_[0].ids == hands_[1].ids);
  st->pub_of_tmpl = pub_of_tmpl_;
  const size_t n_tmpl = pub_of_tmpl_.size();
  st->base.assign(n_tmpl, SIZE_MAX);
  st->actions.assign(n_tmpl, 0);
  st->nbuckets.assign(n_tmpl, 0);
  st->slot_of.assign(n_tmpl, 0);
  double sigma[kMaxActions];
  for (uint32_t t = 0; t < n_tmpl; ++t) {
    const uint32_t pid = pub_of_tmpl_[t];
    if (pid == UINT32_MAX || pub_.nodes[pid].kind != mccfr::NodeKind::kDecision) continue;
    const PublicNode& pn = pub_.nodes[pid];
    st->base[t] = st->probs.size();
    st->actions[t] = uint8_t(pn.num_children);
    st->nbuckets[t] = pn.num_classes;
    st->slot_of[t] = int(pn.aux) - 1;
    st->probs.resize(st->probs.size() + size_t(pn.num_classes) * size_t(pn.num_children));
    for (uint32_t b = 0; b < pn.num_classes; ++b) {
      fn(pid, b, sigma);
      for (uint32_t a = 0; a < pn.num_children; ++a)
        st->probs[st->base[t] + size_t(b) * size_t(pn.num_children) + size_t(a)] = float(sigma[a]);
    }
  }

  struct StreetCache {
    uint64_t board_key = 0;
    std::array<std::vector<uint32_t>, 2> ids;
    std::array<bool, 2> valid{false, false};
  };
  struct ProvCache {
    uint64_t serial = 0;
    std::array<StreetCache, 3> street;
  };

  return [st](uint32_t node, std::span<const Card> board, int actor, float* out) {
    const int k = st->actions[node];
    const int slot = st->slot_of[node];
    const uint32_t nb = st->nbuckets[node];
    const size_t base = st->base[node];
    const int nh = st->hands[size_t(actor)].size();
    const int sp = st->same_hands ? 0 : actor;

    constexpr int kMaxCached = 4;
    thread_local std::array<ProvCache, kMaxCached> ring{};
    thread_local int next_idx = 0;
    ProvCache* pc = nullptr;
    for (auto& e : ring)
      if (e.serial == st->serial) {
        pc = &e;
        break;
      }
    if (!pc) {
      pc = &ring[size_t(next_idx)];
      next_idx = (next_idx + 1) % kMaxCached;
      pc->serial = st->serial;
      for (auto& sc : pc->street) {
        sc.board_key = 0;
        sc.valid = {false, false};
      }
    }
    StreetCache& sc = pc->street[size_t(slot)];
    const uint64_t bkey = pack_board_key(board);
    if (sc.board_key != bkey) {
      sc.board_key = bkey;
      sc.valid = {false, false};
    }
    auto& ids = sc.ids[size_t(sp)];
    if (!sc.valid[size_t(sp)]) {
      ids.resize(size_t(nh));
      CardBucketing::BoardState bs;
      st->buckets->prepare(slot, board.data(), bs);
      CardMask bm = 0;
      for (Card c : board) bm |= card_bit(c);
      const HandSet& hs = st->hands[size_t(sp)];
      for (int i = 0; i < nh; ++i)
        ids[size_t(i)] = (hs.masks[size_t(i)] & bm) ? kNoTiedBucket : st->buckets->bucket(slot, hs.cards[size_t(i)], bs);
      sc.valid[size_t(sp)] = true;
    }
    const float uniform = 1.0f / float(k);
    const float* probs = st->probs.data() + base;
    for (int i = 0; i < nh; ++i) {
      const uint32_t bk = ids[size_t(i)];
      if (bk == kNoTiedBucket || bk >= nb) {
        for (int a = 0; a < k; ++a) out[size_t(a) * size_t(nh) + size_t(i)] = uniform;
      } else {
        const float* p = probs + size_t(bk) * size_t(k);
        for (int a = 0; a < k; ++a) out[size_t(a) * size_t(nh) + size_t(i)] = p[a];
      }
    }
  };
}

void OmahaPostflopGame::export_to_solver_from(const StrategyFn& fn, OmahaSolver& solver) const {
  if (buckets_) throw std::logic_error("OmahaPostflopGame::export_to_solver: requires lossless game");
  std::vector<float> buf;
  double sigma[kMaxActions];
  for (uint32_t pid : decisions_) {
    const PublicNode& pn = pub_.nodes[pid];
    const uint32_t k = pn.num_children, nh = pn.num_classes;
    buf.assign(size_t(k) * size_t(nh), 0.f);
    for (uint32_t c = 0; c < nh; ++c) {
      fn(pid, c, sigma);
      for (uint32_t a = 0; a < k; ++a) buf[size_t(a) * size_t(nh) + size_t(c)] = float(sigma[a]);
    }
    solver.set_average_strategy(refs_[pid], buf.data());
  }
}

// ---------------------------------------------------------------------------
// Blueprint postflop policy lifter & root range extraction (PV7)
// ---------------------------------------------------------------------------

OmahaStrategyProvider make_blueprint_strategy_provider(const nlhe::Blueprint& bp, int root_idx,
                                                       const nlhe::PostflopPolicy& policy,
                                                       std::shared_ptr<const CardBucketing> buckets,
                                                       const std::array<HandSet, 2>& hands) {
  if (root_idx < 0 || root_idx >= int(bp.roots().size()))
    throw std::out_of_range("make_blueprint_strategy_provider: root_idx out of range");
  if (!buckets) throw std::invalid_argument("make_blueprint_strategy_provider: buckets is null");
  const ActionTree& tree = bp.tree_of(root_idx);
  const std::array<uint32_t, kNumStreets> nb = {buckets->buckets(0), buckets->buckets(1), buckets->buckets(2)};
  const TiedTables tables(tree, nb);

  // Pre-extract all normalized bucket rows for this root from `policy` into a flat table (thread-safe & fast).
  std::vector<double> probs(tables.size, 0.0);
  double row_buf[kMaxActions];
  for (uint32_t n = 0; n < tree.size(); ++n) {
    const int k = tables.actions[n];
    if (k == 0) continue;
    const uint32_t pub_id = bp.public_id(root_idx, n);
    const uint32_t nbk = tables.buckets[n];
    const size_t base = tables.base[n];
    for (uint32_t b = 0; b < nbk; ++b) {
      policy.row(pub_id, b, row_buf);
      for (int a = 0; a < k; ++a) probs[base + size_t(b) * size_t(k) + size_t(a)] = row_buf[a];
    }
  }

  OmahaBucketFn bfn = [buckets](Street st, std::span<const Card> board, const HandSet& hs, uint32_t* out) {
    const int slot = street_index(st);
    CardBucketing::BoardState bs;
    buckets->prepare(slot, board.data(), bs);
    CardMask bm = 0;
    for (Card c : board) bm |= card_bit(c);
    for (int i = 0; i < hs.size(); ++i)
      out[i] = (hs.masks[size_t(i)] & bm) ? kNoTiedBucket : buckets->bucket(slot, hs.cards[size_t(i)], bs);
  };
  return make_tied_strategy_provider(tree, hands, tables, probs, /*is_cumulative=*/false, std::move(bfn));
}

std::array<HandSet, 2> extract_blueprint_root_ranges(const VariantGame& game, std::span<const double> profile,
                                                     int root_idx, std::span<const Card> board,
                                                     const std::array<std::vector<float>, 2>& base_weights,
                                                     int max_hands, uint64_t seed) {
  if (!game.blueprint()) throw std::invalid_argument("extract_blueprint_root_ranges: game has no blueprint");
  const nlhe::Blueprint& bp = *game.blueprint();
  if (root_idx < 0 || size_t(root_idx) >= bp.roots().size())
    throw std::out_of_range("extract_blueprint_root_ranges: root_idx out of range");
  const nlhe::PostflopRoot& root = bp.root(root_idx);
  if (root.players != 2) throw std::invalid_argument("extract_blueprint_root_ranges: heads-up postflop roots only");
  const rules::PreflopTree& pt = game.rules_tree();
  const uint32_t num_classes = game.classes().count();

  // Trace path from root (0) to root.pre using parent pointers.
  std::vector<std::pair<int32_t, int>> path;  // (parent_node, action_index)
  int32_t cur = root.pre;
  while (cur > 0) {
    const int32_t par = pt.node(cur).parent;
    if (par < 0) break;
    const auto es = pt.edges(par);
    int act = -1;
    for (size_t a = 0; a < es.size(); ++a)
      if (es[a].child == cur) {
        act = int(a);
        break;
      }
    if (act < 0) throw std::logic_error("extract_blueprint_root_ranges: broken parent chain");
    path.push_back({par, act});
    cur = par;
  }
  std::reverse(path.begin(), path.end());

  // Compute per-class preflop reach for each seat (oop = seat 0 of postflop tree, ip = seat 1).
  std::array<std::vector<double>, 2> cls_reach;
  cls_reach[0].assign(num_classes, 1.0);
  cls_reach[1].assign(num_classes, 1.0);
  for (const auto& [pnode, act] : path) {
    const auto& nd = pt.node(pnode);
    const int p = root.player_of(int(nd.actor));
    if (p < 0) continue;
    const int32_t d = nd.decision;
    const int k = int(nd.num_edges);
    const size_t base = size_t(num_classes) * size_t(pt.action_offset(d));
    for (uint32_t c = 0; c < num_classes; ++c) {
      cls_reach[size_t(p)][c] *= profile[base + size_t(c) * size_t(k) + size_t(act)];
    }
  }

  CardMask bm = 0;
  for (Card c : board) bm |= card_bit(c);
  const int K = game.variant().hole_cards;
  const HandSpace space(K);
  const PreflopClasses& classes = game.classes();

  std::array<HandSet, 2> out;
  for (int p = 0; p < 2; ++p) {
    const auto& bw_vec = base_weights[size_t(p)];
    const bool has_base = !bw_vec.empty();
    if (has_base && bw_vec.size() != size_t(space.size()))
      throw std::invalid_argument("extract_blueprint_root_ranges: base_weights size mismatch");
    std::vector<HoleCards> kept_h;
    std::vector<float> kept_w;
    space.for_each_live(bm, [&](HandIndex id, const HoleCards& h) {
      const float bw = has_base ? bw_vec[size_t(id)] : 1.0f;
      if (!std::isfinite(bw) || bw < 0.f)
        throw std::invalid_argument("extract_blueprint_root_ranges: base_weights must be finite and >= 0");
      if (!(bw > 0.f)) return;
      const uint32_t c = classes.of(h);
      const float w = float(double(bw) * cls_reach[size_t(p)][c]);
      if (w > 0.f) {
        kept_h.push_back(h);
        kept_w.push_back(w);
      }
    });
    if (kept_h.empty()) {
      // Fallback: if all reaches were 0 (e.g. unreached branch), keep uniform live hands.
      space.for_each_live(bm, [&](HandIndex id, const HoleCards& h) {
        const float bw = has_base ? bw_vec[size_t(id)] : 1.0f;
        if (bw > 0.f) {
          kept_h.push_back(h);
          kept_w.push_back(bw);
        }
      });
    }
    if (max_hands > 0 && int(kept_h.size()) > max_hands) {
      std::vector<size_t> idx(kept_h.size());
      std::iota(idx.begin(), idx.end(), 0);
      std::mt19937_64 rng(seed + uint64_t(p) * 1009ull);
      std::shuffle(idx.begin(), idx.end(), rng);
      idx.resize(size_t(max_hands));
      std::vector<HoleCards> sh;
      std::vector<float> sw;
      sh.reserve(size_t(max_hands));
      sw.reserve(size_t(max_hands));
      for (size_t i : idx) {
        sh.push_back(kept_h[i]);
        sw.push_back(kept_w[i]);
      }
      out[size_t(p)] = make_hand_set(K, sh, sw);
    } else {
      out[size_t(p)] = make_hand_set(K, kept_h, kept_w);
    }
  }
  return out;
}

}  // namespace gs::mccfr::variant
