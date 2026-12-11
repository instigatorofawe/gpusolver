// Local best response against a heads-up blueprint (MC12a): see lbr.hpp and docs/design/mc12a.md.
#include "mccfr_engine/lbr.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/hand_eval.hpp"
#include "spot/rich_tree.hpp"
#include "spot/spot.hpp"

namespace gs::mccfr::nlhe {

namespace {

constexpr int K = 169;
constexpr int64_t kChunk = 32;  // deals per work item (the time cap is checked between items)
constexpr int64_t kBlockItems = 2048;  // work items per block (65,536 deals: about 1.2 MB of per-deal state)
constexpr uint16_t kNoBucket = 0xFFFF;
// Stream ids (the `seat` field of the counter) of the deal and of the blueprint's action draws in run 0 / 1.
constexpr uint32_t kDealStream = 200, kRunStream = 201;

using TNodeKind = gs::NodeKind;  // the ActionTree's kinds (not the public tree's)

// The heads-up tree the responder plays at one root: the template, or a richer one with its map to the template.
struct RealTree {
  const ActionTree* tree = nullptr;
  std::unique_ptr<ActionTree> owned;
  int pos = 0;                   // the responder's position (0 OOP, 1 IP)
  spot::RichMap map;            // the identity without extra sizes
  std::vector<int8_t> cc, fold;  // per decision node: its check-or-call child, its fold child (-1: none)
};

// Index of the passive child (check, else call, else the first that is not a fold) and of the fold child.
template <class KindOf>
std::pair<int8_t, int8_t> passive_and_fold(int k, KindOf kind_of) {
  int check = -1, call = -1, other = -1, fold = -1;
  for (int a = 0; a < k; ++a) {
    switch (kind_of(a)) {
      case 0: fold = fold < 0 ? a : fold; break;
      case 1: check = check < 0 ? a : check; break;
      case 2: call = call < 0 ? a : call; break;
      default: other = other < 0 ? a : other; break;
    }
  }
  const int cc = check >= 0 ? check : call >= 0 ? call : other >= 0 ? other : 0;
  return {int8_t(cc), int8_t(fold)};
}
int kind_code(ActionKind k) {
  return k == ActionKind::kFold ? 0 : k == ActionKind::kCheck ? 1 : k == ActionKind::kCall ? 2 : 3;
}
int kind_code(rules::ActKind k) {
  return k == rules::ActKind::kFold ? 0 : k == rules::ActKind::kCheck ? 1 : k == rules::ActKind::kCall ? 2 : 3;
}

void fill_passive(const ActionTree& t, std::vector<int8_t>& cc, std::vector<int8_t>& fold) {
  cc.assign(t.size(), -1);
  fold.assign(t.size(), -1);
  for (uint32_t n = 0; n < t.size(); ++n) {
    if (t.node(n).kind != TNodeKind::kDecision) continue;
    const auto kids = t.children(n);
    const auto [c, f] =
        passive_and_fold(int(kids.size()), [&](int a) { return kind_code(t.node(kids[size_t(a)]).action.kind); });
    cc[n] = c;
    fold[n] = f;
  }
}

spot::RichMap identity_map(const ActionTree& t) {
  spot::RichMap m;
  m.to_tmpl.resize(t.size());
  m.own.assign(t.size(), {});
  for (uint32_t n = 0; n < t.size(); ++n) {
    m.to_tmpl[n] = int32_t(n);
    m.own[n].fill(-1);
    if (t.node(n).kind == TNodeKind::kDecision)
      for (int j = 0; j < t.node(n).num_children; ++j) m.own[n][size_t(j)] = int8_t(j);
  }
  return m;
}

// Equity of hole `h` against every combo o on a 3-5 card board, over every runout of the cards left (h's and o's
// cards removed: each pair's runouts equally likely), ties half; -1 for combos that touch h or the board.
void equity_vector(Hole h, const Card* board, int nb, float* eq) {
  CardMask bm = 0;
  for (int i = 0; i < nb; ++i) bm |= card_bit(board[i]);
  const CardMask hm = h.mask();
  std::array<uint16_t, kNumCombos> cand;
  int nc = 0;
  for (int o = 0; o < kNumCombos; ++o) {
    eq[o] = -1.f;
    if (!(combo_mask(o) & (bm | hm))) cand[size_t(nc++)] = uint16_t(o);
  }
  std::array<Card, kNumCards> rest;
  int nr = 0;
  for (int c = 0; c < kNumCards; ++c)
    if (!((bm | hm) & card_bit(Card(c)))) rest[size_t(nr++)] = Card(c);
  std::array<uint32_t, kNumCombos> half{};
  std::array<Card, 5> full{};
  std::copy(board, board + nb, full.begin());
  uint32_t runs = 0;  // runouts per combo (the same for every combo: C(nr - 2, 5 - nb))
  auto sweep = [&](CardMask run) {
    const BoardEval be(std::span<const Card>(full.data(), 5));
    const HandRank rh = be.rank(h);
    for (int i = 0; i < nc; ++i) {
      const int o = cand[size_t(i)];
      if (combo_mask(o) & run) continue;
      const HandRank ro = be.rank(combo_hole(o));
      half[size_t(o)] += rh > ro ? 2u : rh == ro ? 1u : 0u;
    }
  };
  if (nb == 5) {
    sweep(0);
    runs = 1;
  } else if (nb == 4) {
    for (int a = 0; a < nr; ++a) {
      full[4] = rest[size_t(a)];
      sweep(card_bit(rest[size_t(a)]));
    }
    runs = uint32_t(nr - 2);
  } else {
    for (int a = 0; a < nr; ++a)
      for (int b = a + 1; b < nr; ++b) {
        full[3] = rest[size_t(a)];
        full[4] = rest[size_t(b)];
        sweep(card_bit(rest[size_t(a)]) | card_bit(rest[size_t(b)]));
      }
    runs = uint32_t((nr - 2) * (nr - 3) / 2);
  }
  for (int i = 0; i < nc; ++i) {
    const int o = cand[size_t(i)];
    eq[o] = float(double(half[size_t(o)]) / (2.0 * double(runs)));
  }
}

struct Setup {
  const PreflopGame& g;
  const Policy& pol;
  const LbrOptions& o;
  const rules::PreflopTree& rt;
  const PublicTree& pt;
  const Blueprint* bp = nullptr;
  const Bucketing* bk = nullptr;
  uint32_t n_pre = 0;
  std::array<std::array<double, kNumCombos>, 2> w{};  // initial weights per seat
  std::vector<int8_t> pre_cc, pre_fold;               // per preflop node
  std::vector<std::vector<int8_t>> tmpl_cc;           // per template, per node (check-or-call child)
  std::vector<std::array<int, 2>> real_of_root;       // per root and responder position: index into reals
  std::vector<std::unique_ptr<RealTree>> reals;
  std::vector<double> eqc;                            // kLbr: class equity [i * 169 + j]
  // Subgame: each seat's weight x reach per combo at the root (board combos 0) and its prefix sums.
  int sub = -1;
  std::array<std::vector<double>, 2> sub_r, sub_cum;
  std::array<int16_t, kNumCombos> cls{};
  std::vector<std::string> warnings;

  Setup(const PreflopGame& game, const Policy& policy, const LbrOptions& opt)
      : g(game), pol(policy), o(opt), rt(game.rules_tree()), pt(game.tree()) {}
};

// Counters of one work item.
struct Counts {
  std::array<std::array<int64_t, 3>, 4> actions{};
  int64_t unmapped = 0;
  std::array<int64_t, 3> unmapped_actions{};
};

int action_class(int code) { return code == 0 ? 0 : code <= 2 ? 1 : 2; }  // fold, check or call, bet or raise

class Runner {
 public:
  Runner(const Setup& s, Deal& d, std::array<std::array<uint16_t, kNumCombos>, 3>& buckets,
         std::array<bool, 3>& have_buckets, Counts& counts)
      : s_(s), d_(d), bucket_(buckets), have_bucket_(have_buckets), c_(counts) {}

  // The responder's utility as seat L on the deal (chips; a subgame: relative to half the root's pot).
  double play(int L, RngStream& rng) {
    L_ = L;
    O_ = 1 - L;
    unmapped_hit_ = false;
    have_eq_.fill(false);
    zeroed_ = 0;
    const CardMask hm = d_.hole[size_t(L)].mask();
    const double* init = s_.sub >= 0 ? s_.sub_r[size_t(O_)].data() : s_.w[size_t(O_)].data();
    for (int o = 0; o < kNumCombos; ++o) r_[size_t(o)] = (combo_mask(o) & hm) ? 0.0 : init[o];
    if (s_.sub >= 0) {
      const PostflopRoot& root = s_.bp->root(s_.sub);
      const double u = play_post(s_.sub, rng);
      return u + s_.g.paid_at(uint32_t(root.pre), L) - double(root.pot) / 2;
    }
    uint32_t node = 0;
    for (;;) {
      const PublicNode& pn = s_.pt.node(node);
      if (pn.kind == NodeKind::kTerminal) return s_.g.utility(node, L, d_);
      if (pn.kind == NodeKind::kChance) return play_post(s_.bp->root_of_pre(int32_t(node)), rng);
      int a;
      if (pn.actor == L) {
        a = s_.o.preflop == LbrPreflop::kLbr ? choose_pre(node) : s_.pre_cc[node];
        count(0, code_pre(node, a));
      } else {
        a = opp_pre(node, rng);
      }
      node = s_.pt.child(node, uint32_t(a));
    }
  }

 private:
  // ---- Preflop

  const double* pre_row(uint32_t node, int cls) const {
    const rules::Node& nd = s_.rt.node(int32_t(node));
    return s_.pol.preflop.data() + size_t(K) * size_t(s_.rt.action_offset(nd.decision)) + size_t(cls) * nd.num_edges;
  }
  int code_pre(uint32_t node, int a) const { return kind_code(s_.rt.edges(int32_t(node))[size_t(a)].kind); }

  int sample(const double* p, int k, RngStream& rng) const {
    double z = 0;
    for (int a = 0; a < k; ++a) z += std::max(0.0, p[a]);
    if (!(z > 0)) return int(rng.below(uint32_t(k)));
    double x = rng.uniform() * z;
    int last = 0;
    for (int a = 0; a < k; ++a) {
      if (!(p[a] > 0)) continue;
      last = a;
      x -= p[a];
      if (x < 0) return a;
    }
    return last;
  }

  // The blueprint's preflop action on its class row; the belief keeps each combo's probability of it.
  int opp_pre(uint32_t node, RngStream& rng) {
    const int k = s_.rt.node(int32_t(node)).num_edges;
    const int a = sample(pre_row(node, d_.cls[size_t(O_)]), k, rng);
    for (int o = 0; o < kNumCombos; ++o)
      if (r_[size_t(o)] > 0) r_[size_t(o)] *= pre_row(node, s_.cls[size_t(o)])[a];
    return a;
  }

  // kLbr: preflop all-in equity of the responder's class against a belief (class pairs, deal-count weighted).
  double wp_pre(const std::array<double, kNumCombos>& r) const {
    const int ch = d_.cls[size_t(L_)];
    double num = 0, den = 0;
    for (int o = 0; o < kNumCombos; ++o) {
      const double x = r[size_t(o)];
      if (!(x > 0)) continue;
      num += x * s_.eqc[size_t(ch) * K + size_t(s_.cls[size_t(o)])];
      den += x;
    }
    return den > 0 ? num / den : 0.5;
  }

  // Where a check-or-call line from `node` ends: a preflop terminal, or a postflop terminal of a root's template.
  struct End {
    int root = -1;       // -1: a preflop terminal
    uint32_t node = 0;   // preflop public id, or template node
  };
  End walk_pre(uint32_t node) const {
    for (;;) {
      const PublicNode& pn = s_.pt.node(node);
      if (pn.kind == NodeKind::kTerminal) return {-1, node};
      if (pn.kind == NodeKind::kChance) {
        const int r = s_.bp->root_of_pre(int32_t(node));
        const ActionTree& t = s_.bp->tree_of(r);
        const auto& cc = s_.tmpl_cc[size_t(s_.bp->root(r).tmpl)];
        uint32_t n = 0;
        while (t.node(n).kind == TNodeKind::kDecision || t.node(n).kind == TNodeKind::kChance)
          n = t.children(n)[t.node(n).kind == TNodeKind::kChance ? 0 : size_t(cc[n])];
        return {r, n};
      }
      node = s_.pt.child(node, uint32_t(s_.pre_cc[node]));
    }
  }
  // The responder's (win, lose) payoffs at the end of a check-or-call line (the heuristic: no odd chips).
  std::pair<double, double> win_lose(const End& e) const {
    if (e.root >= 0) return post_win_lose(e.root, s_.bp->tree_of(e.root), e.node);
    const Terminal& t = s_.g.terminals()[size_t(s_.g.terminal_of(e.node))];
    const RakeRule& rk = s_.g.settings().rake;
    const double rake = t.raked ? std::min(rk.rate * double(t.pots.total), t.cap) : 0.0;
    const double ret = double(t.pots.returned[size_t(L_)]), paid = t.paid[size_t(L_)];
    return {ret + double(t.pots.total) - rake - paid, ret - paid};
  }

  int choose_pre(uint32_t node) {
    const auto edges = s_.rt.edges(int32_t(node));
    const double e = wp_pre(r_);
    double best = -std::numeric_limits<double>::infinity();
    int arg = 0;
    for (int a = 0; a < int(edges.size()); ++a) {
      const uint32_t c = uint32_t(edges[size_t(a)].child);
      double v;
      if (edges[size_t(a)].kind == rules::ActKind::kFold) {
        v = s_.g.utility(c, L_, d_);  // a fold's payoff does not depend on the cards
      } else {
        const PublicNode& cn = s_.pt.node(c);
        const End end = walk_pre(c);
        const auto [win, lose] = win_lose(end);
        const int f = cn.kind == NodeKind::kDecision ? s_.pre_fold[c] : -1;
        if (f < 0) {
          v = lose + e * (win - lose);
        } else {
          double fp = 0, z = 0;
          for (int o = 0; o < kNumCombos; ++o) {
            const double x = r_[size_t(o)];
            if (!(x > 0)) continue;
            const double pf = pre_row(c, s_.cls[size_t(o)])[f];
            fp += x * pf;
            z += x;
            r2_[size_t(o)] = x * (1 - pf);
          }
          fp = z > 0 ? fp / z : 0;
          double ec = e;
          if (s_.o.equity == LbrEquity::kCallingRange) {
            for (int o = 0; o < kNumCombos; ++o)
              if (!(r_[size_t(o)] > 0)) r2_[size_t(o)] = 0;
            ec = wp_pre(r2_);
          }
          const double won = s_.g.utility(s_.pt.child(c, uint32_t(f)), L_, d_);
          v = fp * won + (1 - fp) * (lose + ec * (win - lose));
        }
      }
      if (a == 0 || v > best + 1e-9 * (1 + std::abs(best))) {  // ties: the first
        best = v;
        arg = a;
      }
    }
    return arg;
  }

  // ---- Postflop

  const std::array<uint16_t, kNumCombos>& buckets(int slot) {
    if (!have_bucket_[size_t(slot)]) {
      s_.bk->board_buckets(std::span<const Card>(d_.board.data(), size_t(3 + slot)), bucket_[size_t(slot)]);
      have_bucket_[size_t(slot)] = true;
    }
    return bucket_[size_t(slot)];
  }
  const std::array<float, kNumCombos>& equities(int slot) {
    if (!have_eq_[size_t(slot)]) {
      equity_vector(d_.hole[size_t(L_)], d_.board.data(), 3 + slot, eq_[size_t(slot)].data());
      have_eq_[size_t(slot)] = true;
    }
    return eq_[size_t(slot)];
  }
  // The board's cards leave the belief as they are dealt.
  void remove_board(int slot) {
    const int nb = 3 + slot;
    if (zeroed_ >= nb) return;
    CardMask m = 0;
    for (int i = zeroed_; i < nb; ++i) m |= card_bit(d_.board[size_t(i)]);
    for (int o = 0; o < kNumCombos; ++o)
      if (combo_mask(o) & m) r_[size_t(o)] = 0;
    zeroed_ = nb;
  }
  double wp(const std::array<double, kNumCombos>& r, const std::array<float, kNumCombos>& eq) const {
    double num = 0, den = 0;
    for (int o = 0; o < kNumCombos; ++o) {
      const double x = r[size_t(o)];
      if (!(x > 0) || eq[size_t(o)] < 0) continue;
      num += x * double(eq[size_t(o)]);
      den += x;
    }
    return den > 0 ? num / den : 0.5;
  }

  std::pair<double, double> post_win_lose(int r, const ActionTree& t, uint32_t n) const {
    const PostflopRoot& root = s_.bp->root(r);
    const TreeNode& tn = t.node(n);
    const int me = L_ == root.oop ? 0 : 1;
    // The tree's commitments are engine units (blueprint.hpp): x chip_unit in chips.
    const double x_me = double(root.c_pre + s_.bp->to_chips(tn.commit[size_t(me)]));
    const double x_ot = double(root.c_pre + s_.bp->to_chips(tn.commit[size_t(1 - me)]));
    const double m = std::min(x_me, x_ot);
    const double total = double(root.pot - 2 * root.c_pre) + 2 * m;
    const RakeRule& rk = s_.g.settings().rake;
    // Cap tier by seats dealt, as the game settles it (nlhe_game.cpp post_cap_); run() refuses all but 2 seats today.
    const double rake =
        rk.raked() && total > 0 ? std::min(rk.rate * total, rk.cap_for(s_.g.num_players(), 2)) : 0.0;
    const double paid = x_me + double(s_.rt.dead()[size_t(L_)]);
    return {(x_me - m) + total - rake - paid, -paid};
  }

  // The blueprint's probability of each rich child at rich node n for the template row `trow` (summed over the
  // template actions that map onto it).
  void rich_probs(const RealTree& rt, uint32_t n, const double* trow, int kt, double* out, int k) const {
    std::fill(out, out + k, 0.0);
    for (int j = 0; j < kt; ++j) {
      const int a = rt.map.own[n][size_t(j)];
      if (a >= 0) out[a] += trow[j];
    }
  }

  // The blueprint's action at rich node n (it is the actor), from its bucket's row; the belief follows. At a node
  // the translation cannot place (the template has no decision left there: it plays the hand out to showdown) the
  // blueprint checks or calls, the same for every combo (so the belief does not change). choose_post values the
  // blueprint's fold at such a node through the same rule (rt.cc).
  int opp_post(int r, const RealTree& rt, uint32_t n, int slot, RngStream& rng) {
    const ActionTree& t = *rt.tree;
    const int k = t.node(n).num_children;
    const int32_t tn = rt.map.to_tmpl[n];
    if (tn < 0) {
      const int a = rt.cc[n];
      ++c_.unmapped;
      ++c_.unmapped_actions[size_t(action_class(kind_code(t.node(t.children(n)[size_t(a)]).action.kind)))];
      unmapped_hit_ = true;
      return a;
    }
    const ActionTree& tt = s_.bp->tree_of(r);
    const int kt = tt.node(uint32_t(tn)).num_children;
    const uint32_t pub = s_.bp->public_id(r, uint32_t(tn));
    const auto& bkt = buckets(slot);
    std::array<double, 32> row{}, p{};
    const int own = combo_index(d_.hole[size_t(O_)]);
    s_.pol.postflop->row(pub, bkt[size_t(own)], row.data());
    rich_probs(rt, n, row.data(), kt, p.data(), k);
    const int a = sample(p.data(), k, rng);
    for (int o = 0; o < kNumCombos; ++o) {
      if (!(r_[size_t(o)] > 0) || bkt[size_t(o)] == kNoBucket) continue;
      s_.pol.postflop->row(pub, bkt[size_t(o)], row.data());
      double pa = 0;
      for (int j = 0; j < kt; ++j)
        if (rt.map.own[n][size_t(j)] == a) pa += row[size_t(j)];
      r_[size_t(o)] *= pa;
    }
    return a;
  }

  uint32_t walk_post(const RealTree& rt, uint32_t n) const {
    const ActionTree& t = *rt.tree;
    while (t.node(n).kind == TNodeKind::kDecision || t.node(n).kind == TNodeKind::kChance)
      n = t.children(n)[t.node(n).kind == TNodeKind::kChance ? 0 : size_t(rt.cc[n])];
    return n;
  }

  int choose_post(int r, const RealTree& rt, uint32_t n, int slot) {
    const ActionTree& t = *rt.tree;
    const auto kids = t.children(n);
    const auto& eq = equities(slot);
    const double e = wp(r_, eq);
    const auto& bkt = buckets(slot);
    double best = -std::numeric_limits<double>::infinity();
    int arg = 0;
    std::array<double, 32> row{};
    for (int a = 0; a < int(kids.size()); ++a) {
      const uint32_t c = kids[size_t(a)];
      const TreeNode& cn = t.node(c);
      double v;
      if (cn.kind == TNodeKind::kFold) {
        v = post_win_lose(r, t, c).second;  // the responder folds: what it put in is lost
      } else {
        const auto [win, lose] = post_win_lose(r, t, walk_post(rt, c));
        const int f = cn.kind == TNodeKind::kDecision ? rt.fold[c] : -1;
        if (f < 0) {
          v = lose + e * (win - lose);
        } else {
          // The blueprint faces a bet: its fold probability per combo at the mapped template node.
          const int32_t tn = rt.map.to_tmpl[c];
          double fp = 0, z = 0;
          if (tn < 0) {
            // Unmapped: the blueprint's passive continuation (opp_post), which folds only if its passive child
            // is the fold (never: facing a bet it calls).
            fp = rt.cc[c] == f ? 1.0 : 0.0;
            for (int o = 0; o < kNumCombos; ++o) r2_[size_t(o)] = r_[size_t(o)] * (1 - fp);
          } else {
            const ActionTree& tt = s_.bp->tree_of(r);
            const int kt = tt.node(uint32_t(tn)).num_children;
            const uint32_t pub = s_.bp->public_id(r, uint32_t(tn));
            for (int o = 0; o < kNumCombos; ++o) {
              const double x = r_[size_t(o)];
              r2_[size_t(o)] = 0;
              if (!(x > 0) || bkt[size_t(o)] == kNoBucket) continue;
              s_.pol.postflop->row(pub, bkt[size_t(o)], row.data());
              double pf = 0;
              for (int j = 0; j < kt; ++j)
                if (rt.map.own[c][size_t(j)] == f) pf += row[size_t(j)];
              fp += x * pf;
              z += x;
              r2_[size_t(o)] = x * (1 - pf);
            }
            fp = z > 0 ? fp / z : 0;
          }
          const double ec = s_.o.equity == LbrEquity::kCallingRange ? wp(r2_, eq) : e;
          const double won = post_win_lose(r, t, t.children(c)[size_t(f)]).first;  // the blueprint folds
          v = fp * won + (1 - fp) * (lose + ec * (win - lose));
        }
      }
      if (a == 0 || v > best + 1e-9 * (1 + std::abs(best))) {  // ties: the first
        best = v;
        arg = a;
      }
    }
    return arg;
  }

  double play_post(int r, RngStream& rng) {
    const PostflopRoot& root = s_.bp->root(r);
    const int pos = L_ == root.oop ? 0 : 1;
    const RealTree& rt = *s_.reals[size_t(s_.real_of_root[size_t(r)][size_t(pos)])];
    const ActionTree& t = *rt.tree;
    uint32_t n = 0;
    for (;;) {
      const TreeNode& tn = t.node(n);
      if (tn.kind == TNodeKind::kFold || tn.kind == TNodeKind::kShowdown)
        return post_terminal_utility(s_.g, r, t, n, L_, d_);
      if (tn.kind == TNodeKind::kChance) {
        n = t.children(n)[0];
        continue;
      }
      const int slot = street_index(tn.street);
      remove_board(slot);
      int a;
      if (tn.player == pos) {
        a = choose_post(r, rt, n, slot);
        count(1 + slot, kind_code(t.node(t.children(n)[size_t(a)]).action.kind));
      } else {
        a = opp_post(r, rt, n, slot, rng);
      }
      n = t.children(n)[size_t(a)];
    }
  }

  void count(int street, int code) { ++c_.actions[size_t(street)][size_t(action_class(code))]; }

 public:
  bool unmapped_hit() const { return unmapped_hit_; }  // the last play() reached an unmapped blueprint decision

 private:

  const Setup& s_;
  Deal& d_;
  std::array<std::array<uint16_t, kNumCombos>, 3>& bucket_;
  std::array<bool, 3>& have_bucket_;
  Counts& c_;
  int L_ = 0, O_ = 1;
  int zeroed_ = 0;
  bool unmapped_hit_ = false;
  std::array<double, kNumCombos> r_{}, r2_{};
  std::array<std::array<float, kNumCombos>, 3> eq_{};
  std::array<bool, 3> have_eq_{};
};

void build(Setup& s) {
  const PreflopGame& g = s.g;
  if (g.num_players() != 2) throw std::invalid_argument("LBR needs a heads-up game (2 seats)");
  const size_t want = size_t(K) * size_t(s.rt.counts().actions);
  if (s.pol.preflop.size() != want)
    throw std::invalid_argument("LBR: the profile has " + std::to_string(s.pol.preflop.size()) +
                                " entries, the tree needs " + std::to_string(want));
  s.bp = g.blueprint();
  s.bk = g.buckets();
  if (s.bp && !s.pol.postflop) throw std::invalid_argument("LBR: a blueprint needs its postflop strategy");
  if (s.o.deals < 1) throw std::invalid_argument("LBR: deals must be at least 1");
  s.n_pre = g.preflop_nodes();
  for (int c = 0; c < kNumCombos; ++c) s.cls[size_t(c)] = int16_t(hand_class_of_combo(c));
  const auto& ws = g.settings().weights;
  for (int p = 0; p < 2; ++p)
    for (int c = 0; c < kNumCombos; ++c) s.w[size_t(p)][size_t(c)] = ws.empty() ? 1.0 : double(ws[size_t(p)][size_t(c)]);
  // Preflop: check-or-call and fold edges.
  s.pre_cc.assign(s.rt.size(), -1);
  s.pre_fold.assign(s.rt.size(), -1);
  for (int32_t id = 0; id < int32_t(s.rt.size()); ++id) {
    if (s.rt.node(id).kind != rules::NodeKind::kDecision) continue;
    const auto e = s.rt.edges(id);
    const auto [c, f] = passive_and_fold(int(e.size()), [&](int a) { return kind_code(e[size_t(a)].kind); });
    s.pre_cc[size_t(id)] = c;
    s.pre_fold[size_t(id)] = f;
  }
  // A subgame starts at a flop root and never uses the preflop rule, so it needs no class table.
  if (s.o.preflop == LbrPreflop::kLbr && s.o.root < 0) {
    if (!s.o.preflop_table) throw std::invalid_argument("LBR: preflop \"lbr\" needs the heads-up class table");
    s.eqc.resize(size_t(K) * K);
    for (int i = 0; i < K; ++i)
      for (int j = 0; j < K; ++j) s.eqc[size_t(i) * K + size_t(j)] = s.o.preflop_table->equity(i, j);
  }
  if (!s.bp && !s.o.extra_bets.empty())
    s.warnings.push_back("extra sizes \"" + s.o.extra_bets +
                         "\" ignored: the solution has no postflop blueprint (push/fold or preflop only), so the "
                         "responder plays the preflop tree's actions only");
  // Postflop: the template's or a richer tree per (template, responder position).
  if (s.bp) {
    std::set<std::string> kept;  // size lists richer_spot leaves as they are
    s.tmpl_cc.resize(size_t(s.bp->num_templates()));
    for (int t = 0; t < s.bp->num_templates(); ++t) {
      std::vector<int8_t> f;
      fill_passive(s.bp->template_tree(t), s.tmpl_cc[size_t(t)], f);
    }
    std::map<std::pair<int, int>, int> made;
    s.real_of_root.resize(s.bp->roots().size());
    for (int r = 0; r < int(s.bp->roots().size()); ++r)
      for (int pos = 0; pos < 2; ++pos) {
        const int tmpl = s.bp->root(r).tmpl;
        auto it = made.find({tmpl, pos});
        if (it == made.end()) {
          auto rt = std::make_unique<RealTree>();
          rt->pos = pos;
          const ActionTree& tt = s.bp->template_tree(tmpl);
          if (s.o.extra_bets.empty()) {
            rt->tree = &tt;
            rt->map = identity_map(tt);
          } else {
            std::vector<std::string> ne;
            const spot::HuSpot hs = spot::compile(
                spot::richer_spot(s.bp->root_spot(r, spot::kTemplateBoard), pos, s.o.extra_bets, &ne));
            kept.insert(ne.begin(), ne.end());
            rt->owned = std::make_unique<ActionTree>(hs.tree);
            rt->tree = rt->owned.get();
            rt->map = spot::map_rich(*rt->tree, tt, pos);
          }
          fill_passive(*rt->tree, rt->cc, rt->fold);
          s.reals.push_back(std::move(rt));
          it = made.emplace(std::make_pair(tmpl, pos), int(s.reals.size() - 1)).first;
        }
        s.real_of_root[size_t(r)][size_t(pos)] = it->second;
      }
    if (!kept.empty()) {
      std::string list;
      for (const std::string& k : kept) list += (list.empty() ? "" : ", ") + k;
      s.warnings.push_back("extra sizes not added to these size lists (a donk street set to \"none\", or one size "
                           "after a raise, shared by both seats): " + list);
    }
  }
  // Subgame: the seats' reach at the root, per combo.
  if (s.o.root >= 0) {
    if (!s.bp || s.bp->root_of_pre(s.o.root) < 0)
      throw std::invalid_argument("LBR: the subgame root is not a flop root with postflop");
    s.sub = s.bp->root_of_pre(s.o.root);
    CardMask fm = 0;
    for (Card c : s.o.flop) {
      if (c >= kNumCards || (fm & card_bit(c))) throw std::invalid_argument("LBR: the subgame needs three distinct flop cards");
      fm |= card_bit(c);
    }
    std::array<std::array<double, K>, 2> reach;
    for (auto& x : reach) x.fill(1.0);
    for (int32_t id = s.o.root; s.rt.node(id).parent >= 0; id = s.rt.node(id).parent) {
      const int32_t par = s.rt.node(id).parent;
      const rules::Node& pn = s.rt.node(par);
      const int a = s.rt.node(id).index_in_parent;
      const double* base =
          s.pol.preflop.data() + size_t(K) * size_t(s.rt.action_offset(pn.decision));
      for (int c = 0; c < K; ++c) reach[size_t(pn.actor)][size_t(c)] *= base[size_t(c) * pn.num_edges + size_t(a)];
    }
    for (int p = 0; p < 2; ++p) {
      auto& r = s.sub_r[size_t(p)];
      auto& cum = s.sub_cum[size_t(p)];
      r.assign(kNumCombos, 0.0);
      cum.assign(kNumCombos, 0.0);
      double tot = 0;
      for (int c = 0; c < kNumCombos; ++c) {
        if (!(combo_mask(c) & fm)) r[size_t(c)] = s.w[size_t(p)][size_t(c)] * reach[size_t(p)][size_t(s.cls[size_t(c)])];
        tot += r[size_t(c)];
        cum[size_t(c)] = tot;
      }
      if (!(tot > 0)) throw std::invalid_argument("LBR: a seat never reaches the subgame root");
    }
  }
}

// One deal of the subgame: both hands from the seats' reach (disjoint), turn and river from the rest.
void deal_sub(const Setup& s, RngStream& rng, Deal& d) {
  d.ranked = 0;
  d.board_ready = false;
  d.bucketed = 0;
  CardMask fm = 0;
  for (int i = 0; i < 3; ++i) {
    d.board[size_t(i)] = s.o.flop[size_t(i)];
    fm |= card_bit(s.o.flop[size_t(i)]);
  }
  auto draw = [&](int p) {
    const auto& cum = s.sub_cum[size_t(p)];
    const double x = rng.uniform() * cum.back();
    const auto it = std::upper_bound(cum.begin(), cum.end(), x);
    return int(it == cum.end() ? kNumCombos - 1 : it - cum.begin());
  };
  for (uint64_t tries = 0;; ++tries) {
    if (tries > (uint64_t(1) << 24)) throw std::runtime_error("LBR: the subgame's ranges do not deal together");
    const int a = draw(0), b = draw(1);
    if (combo_mask(a) & combo_mask(b)) continue;
    d.hole[0] = combo_hole(a);
    d.hole[1] = combo_hole(b);
    break;
  }
  for (int p = 0; p < 2; ++p) d.cls[size_t(p)] = uint8_t(hand_class_of(d.hole[size_t(p)]));
  const CardMask used = fm | d.hole[0].mask() | d.hole[1].mask();
  std::array<Card, kNumCards> rest;
  int m = 0;
  for (int c = 0; c < kNumCards; ++c)
    if (!(used & card_bit(Card(c)))) rest[size_t(m++)] = Card(c);
  for (int i = 0; i < 2; ++i) {
    const int j = i + int(rng.below(uint32_t(m - i)));
    std::swap(rest[size_t(i)], rest[size_t(j)]);
    d.board[size_t(3 + i)] = rest[size_t(i)];
  }
}

}  // namespace

double post_terminal_utility(const PreflopGame& game, int root, const ActionTree& tree, uint32_t node, int seat,
                             const Deal& d) {
  const PostflopRoot& R = game.blueprint()->root(root);
  if (seat != R.oop && seat != R.ip) return -game.paid_at(uint32_t(R.pre), seat);
  const TreeNode& tn = tree.node(node);
  const int me = seat == R.oop ? 0 : 1;
  const int other = R.oop + R.ip - seat;
  // The tree's commitments are engine units (blueprint.hpp): x chip_unit in chips.
  const Blueprint& bp = *game.blueprint();
  const double x_me = double(R.c_pre + bp.to_chips(tn.commit[size_t(me)]));
  const double x_ot = double(R.c_pre + bp.to_chips(tn.commit[size_t(1 - me)]));
  const double m = std::min(x_me, x_ot);
  const double total = double(R.pot - 2 * R.c_pre) + 2 * m;  // dead money (antes, folded seats) + matched chips
  const RakeRule& rk = game.settings().rake;
  const double rake = rk.raked() && total > 0 ? std::min(rk.rate * total, rk.cap_for(game.num_players(), 2)) : 0.0;
  const double paid = x_me + double(game.rules_tree().dead()[size_t(seat)]);
  if (tn.kind == gs::NodeKind::kFold) {
    const int folder = tn.player == 0 ? R.oop : R.ip;
    return folder == seat ? -paid : (x_me - m) + total - rake - paid;
  }
  const BoardEval be(std::span<const Card>(d.board.data(), 5));
  const HandRank a = be.rank(d.hole[size_t(seat)]), b = be.rank(d.hole[size_t(other)]);
  if (a < b) return -paid;
  if (a > b) return (x_me - m) + total - rake - paid;
  // A split, as PreflopGame pays it: whole chip units each, the odd unit and anything below a unit to the first
  // seat in seat order.
  const Chips u = game.rules_tree().spot().chip_unit;
  const Chips tot = Chips(std::llround(total));
  const Chips units = tot / u, below = tot % u;
  double won = double((units / 2) * u);
  if (seat < other) won += double((units % 2) * u + below);
  return (x_me - m) + won - rake / 2 - paid;
}

LbrResult local_best_response(const PreflopGame& game, const Policy& policy, const LbrOptions& options,
                              ThreadPool* pool) {
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  Setup s(game, policy, options);
  build(s);
  // Deals run in blocks of kBlockItems work items (memory: one block's per-deal values, whatever options.deals
  // is); within a block, work items go to the pool, then the block is reduced in deal order (the same bits for
  // any thread count, as one pass over every deal).
  const int64_t n = options.deals;
  const int64_t items = (n + kChunk - 1) / kChunk;
  const int64_t block = std::min<int64_t>(items, kBlockItems);
  std::vector<double> v0(size_t(block * kChunk)), v1(size_t(block * kChunk));
  std::vector<uint8_t> hit(size_t(block * kChunk));  // bit p: run p reached an unmapped decision
  std::vector<uint8_t> done(static_cast<size_t>(block));
  std::vector<Counts> counts(static_cast<size_t>(block));
  std::atomic<bool> stop{false};
  LbrResult res;
  res.bb = double(game.rules_tree().spot().bb);
  std::array<double, 3> sum{}, sq{};
  double unmapped_sum = 0;
  int64_t m = 0;
  for (int64_t b0 = 0; b0 < items; b0 += block) {
    if (stop.load(std::memory_order_relaxed)) {
      res.timed_out = true;
      break;
    }
    const int64_t nb = std::min(block, items - b0);
    std::fill(done.begin(), done.end(), uint8_t(0));
    std::fill(counts.begin(), counts.end(), Counts{});
    auto body = [&](size_t j, int) {
      if (stop.load(std::memory_order_relaxed)) return;
      if (options.max_seconds > 0 &&
          std::chrono::duration<double>(clock::now() - t0).count() > options.max_seconds) {
        stop.store(true, std::memory_order_relaxed);
        return;
      }
      Deal d{};
      std::array<std::array<uint16_t, kNumCombos>, 3> buckets;
      std::array<bool, 3> have{};
      auto runner = std::make_unique<Runner>(s, d, buckets, have, counts[j]);
      const int64_t it = b0 + int64_t(j);
      const int64_t b = it * kChunk, e = std::min(n, b + kChunk);
      for (int64_t i = b; i < e; ++i) {
        const size_t k = size_t(i - b0 * kChunk);
        RngStream dr(options.seed, uint64_t(i), kDealStream, RngPurpose::kValuePass);
        if (s.sub >= 0) deal_sub(s, dr, d);
        else game.deal(dr, d);
        have.fill(false);
        RngStream r0(options.seed, uint64_t(i), kRunStream, RngPurpose::kValuePass);
        v0[k] = runner->play(0, r0);
        uint8_t h = runner->unmapped_hit() ? 1 : 0;
        RngStream r1(options.seed, uint64_t(i), kRunStream + 1, RngPurpose::kValuePass);
        v1[k] = runner->play(1, r1);
        h |= runner->unmapped_hit() ? 2 : 0;
        hit[k] = h;
      }
      done[j] = 1;
    };
    if (pool) pool->parallel_for(0, size_t(nb), 1, body);
    else
      for (size_t j = 0; j < size_t(nb); ++j) body(j, 0);

    // Reduce the block in deal order.
    for (int64_t j = 0; j < nb; ++j) {
      if (!done[size_t(j)]) {
        res.timed_out = true;
        continue;
      }
      const Counts& c = counts[size_t(j)];
      for (int a = 0; a < 4; ++a)
        for (int k = 0; k < 3; ++k) res.actions[size_t(a)][size_t(k)] += c.actions[size_t(a)][size_t(k)];
      res.unmapped += c.unmapped;
      for (int k = 0; k < 3; ++k) res.unmapped_actions[size_t(k)] += c.unmapped_actions[size_t(k)];
      const int64_t b = (b0 + j) * kChunk, e = std::min(n, b + kChunk);
      for (int64_t i = b; i < e; ++i) {
        const size_t k = size_t(i - b0 * kChunk);
        const double x[3] = {v0[k], v1[k], 0.5 * (v0[k] + v1[k])};
        for (int q = 0; q < 3; ++q) {
          sum[size_t(q)] += x[q];
          sq[size_t(q)] += x[q] * x[q];
        }
        if (hit[k] & 1) {
          ++res.unmapped_runs;
          unmapped_sum += 0.5 * v0[k];
        }
        if (hit[k] & 2) {
          ++res.unmapped_runs;
          unmapped_sum += 0.5 * v1[k];
        }
        ++m;
      }
    }
  }
  res.deals = m;
  res.unmapped_value = m > 0 ? unmapped_sum / double(m) : 0.0;
  res.warnings = s.warnings;
  auto stat = [&](int j, double& mean, double& se) {
    mean = m > 0 ? sum[size_t(j)] / double(m) : 0.0;
    const double var = m > 1 ? std::max(0.0, (sq[size_t(j)] - double(m) * mean * mean) / double(m - 1)) : 0.0;
    se = m > 0 ? std::sqrt(var / double(m)) : 0.0;
  };
  stat(0, res.value[0], res.se[0]);
  stat(1, res.value[1], res.se[1]);
  stat(2, res.lbr, res.lbr_se);
  for (const auto& rt : s.reals)
    if (rt->owned)
      res.rich_nodes[size_t(rt->pos)] = std::max<int64_t>(res.rich_nodes[size_t(rt->pos)], int64_t(rt->tree->size()));
  res.seconds = std::chrono::duration<double>(clock::now() - t0).count();
  return res;
}

}  // namespace gs::mccfr::nlhe
