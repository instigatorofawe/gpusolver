#include "gpusolver/node_values.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include "gpusolver/combos.hpp"
#include "gpusolver/range.hpp"

namespace gs {

namespace {

// Cards that can come at a chance node of `street` (dealt after it), given both players' hands: pfs's
// chance factor (45 after the flop, 44 after the turn), as RefSolver / CpuEngine use.
int chance_cards(Street street) { return kNumCards - (3 + street_index(street)) - 4; }

CardMask instance_mask(const TreeLayout& L, Street s, int b) {
  const BoardInstance& bi = L.board(s, b);
  CardMask m = 0;
  for (int k = 0; k < bi.num_cards; ++k) m |= card_bit(bi.cards[k]);
  return m;
}

// EV row entry of a hand with no matchups at the pass (its EV reads as 0; action EVs need the distinction
// from a real EV of 0, e.g. a fold). A normal float, so the test survives -ffast-math.
constexpr float kNoValue = std::numeric_limits<float>::lowest();

}  // namespace

struct ValueEvaluator::Chain {
  std::vector<NodeRef> nodes;  // root .. at
};

RangeValues range_values(const NodeValues& v) {
  RangeValues r;
  double ev = 0, eq = 0;
  for (size_t i = 0; i < v.reach.size(); ++i) {
    r.combos += double(v.reach[i]);
    const double w = double(v.reach[i]) * v.matchups[i];
    if (w > 0) {
      r.weight += w;
      if (!v.equity.empty()) eq += w * double(v.equity[i]);
    }
    if (!v.ev.empty() && v.weight[i] > 0) {
      r.value_weight += double(v.weight[i]);
      ev += double(v.weight[i]) * double(v.ev[i]);
    }
  }
  if (r.weight > 0) r.equity = eq / r.weight;
  if (r.value_weight > 0) r.ev = ev / r.value_weight;
  return r;
}

ValueEvaluator::ValueEvaluator(Solver& solver, bool capture)
    : solver_(solver), capture_(capture), tree_(solver.tree()), layout_(solver.layout()) {
  for (int p = 0; p < 2; ++p) nh_[p] = solver.num_hands(p);
  starting_pot_ = double(tree_.config().starting_pot);
  const size_t n = tree_.size();
  kprod_.assign(n, 1.0);
  inst_base_.assign(n, -1);
  for (uint32_t i = 0; i < n; ++i) {  // a parent's id is always smaller than its children's (action_tree.hpp)
    const TreeNode& N = tree_.node(i);
    if (N.parent >= int32_t(i)) throw std::logic_error("ValueEvaluator: node ids not in parent-first order");
    if (N.parent >= 0) {
      const TreeNode& P = tree_.node(uint32_t(N.parent));
      kprod_[i] = kprod_[size_t(N.parent)] * (P.kind == NodeKind::kChance ? double(chance_cards(P.street)) : 1.0);
    }
    if (N.street != Street::kRiver) {
      inst_base_[i] = n_upper_;
      n_upper_ += layout_.num_boards(N.street);
    }
  }
  perms_ = hand_permutations({solver.hands(0), solver.hands(1)});
}

ValueEvaluator::~ValueEvaluator() = default;

void ValueEvaluator::publish_bytes() {
  size_t b = (upper_[0].capacity() + upper_[1].capacity() + wt_[0].capacity() + wt_[1].capacity()) * sizeof(float);
  for (const auto& ix : rix_)
    if (ix)
      b += ix->concat_order().size() * 2 + ix->segments().size() * 2 + ix->lookups().size() * sizeof(TravLookup) +
           size_t(ix->n_boards()) * size_t(ix->n_trav() + ix->n_opp()) * 4;
  bytes_.store(b, std::memory_order_relaxed);
}

float* ValueEvaluator::upper_row(int p, NodeRef at) {
  return upper_[p].data() + size_t(inst_base_[at.node] + at.board) * size_t(nh_[p]);
}

float* ValueEvaluator::weight_row(int p, NodeRef at) {
  return wt_[p].data() + size_t(inst_base_[at.node] + at.board) * size_t(nh_[p]);
}

void ValueEvaluator::reserve() {
  for (int p = 0; p < 2; ++p) {
    upper_[p].resize(size_t(n_upper_) * size_t(nh_[p]));
    wt_[p].resize(size_t(n_upper_) * size_t(nh_[p]));
  }
  publish_bytes();
}

void ValueEvaluator::value_pass() {
  if (n_upper_ > 0) {
    reserve();
    for (int p = 0; p < 2; ++p) {
      const double n_comb = solver_.num_combinations();
      const int nt = nh_[p];
      const bool ok = capture_ && solver_.average_cfv(p, [&](NodeRef at, const float* cfv) {
        const double scale = n_comb * kprod_[at.node];
        float* dst = upper_row(p, at);
        for (int i = 0; i < nt; ++i) dst[i] = float(double(cfv[i]) * scale);
      });
      if (!ok) generic_pass(p);
    }
    finish_pass(0, 0, {solver_.initial_weights(0), solver_.initial_weights(1)});
  }
  has_values_ = true;
  values_iteration_ = solver_.iterations();
}

void ValueEvaluator::finish_pass(uint32_t node, int board, const std::array<std::vector<float>, 2>& reach) {
  const TreeNode& N = tree_.node(node);
  if (N.street == Street::kRiver) return;
  const CardMask bm = instance_mask(layout_, N.street, board);
  for (int p = 0; p < 2; ++p) {
    const std::vector<double> m = matchups(reach[1 - p], p, bm);
    const double base = 0.5 * starting_pot_ + double(N.commit[p]);
    float* ev = upper_row(p, {node, board});
    float* w = weight_row(p, {node, board});
    for (int i = 0; i < nh_[p]; ++i) {
      const double mi = m[size_t(i)];
      if (mi > 0) {
        ev[i] = float(double(ev[i]) / mi + base);
        w[i] = float(double(reach[p][size_t(i)]) * mi);
      } else {
        ev[i] = kNoValue;
        w[i] = 0.f;
      }
    }
  }
  switch (N.kind) {
    case NodeKind::kDecision: {
      const auto kids = tree_.children(node);
      const int a_p = N.player, n = nh_[a_p];
      const std::vector<float> s = solver_.average_strategy({node, board});
      std::array<std::vector<float>, 2> r = reach;
      for (size_t a = 0; a < kids.size(); ++a) {
        const float* sa = s.data() + a * size_t(n);
        for (int i = 0; i < n; ++i) r[a_p][size_t(i)] = reach[a_p][size_t(i)] * sa[i];
        finish_pass(kids[a], board, r);
      }
      break;
    }
    case NodeKind::kChance: {
      const auto [b0, b1] = layout_.child_boards(N.street, board);
      for (int cb = b0; cb < b1; ++cb) finish_pass(tree_.children(node)[0], cb, reach);
      break;
    }
    default:
      break;
  }
}

void ValueEvaluator::generic_pass(int p) {
  std::vector<double> out(static_cast<size_t>(nh_[p]));
  eval(0, 0, p, solver_.initial_weights(1 - p).data(), out.data(), true, nullptr);
}

ValueEvaluator::Chain ValueEvaluator::chain(NodeRef at) const {
  Chain c;
  uint32_t n = at.node;
  int b = at.board;
  c.nodes.push_back({n, b});
  while (tree_.node(n).parent >= 0) {
    const uint32_t par = uint32_t(tree_.node(n).parent);
    if (tree_.node(par).kind == NodeKind::kChance) b = layout_.parent_board(tree_.node(n).street, b);
    n = par;
    c.nodes.push_back({n, b});
  }
  std::reverse(c.nodes.begin(), c.nodes.end());
  return c;
}

std::vector<float> ValueEvaluator::reach(NodeRef at, int p) const {
  if (at.node >= tree_.size() || at.board < 0 || at.board >= layout_.num_boards(tree_.node(at.node).street))
    throw std::out_of_range("ValueEvaluator: bad node instance");
  const Chain c = chain(at);
  std::vector<float> r = solver_.initial_weights(p);
  const int n = nh_[p];
  for (size_t k = 0; k + 1 < c.nodes.size(); ++k) {
    const NodeRef x = c.nodes[k];
    const TreeNode& N = tree_.node(x.node);
    if (N.kind != NodeKind::kDecision || N.player != p) continue;
    const auto kids = tree_.children(x.node);
    const int a = int(std::find(kids.begin(), kids.end(), c.nodes[k + 1].node) - kids.begin());
    const std::vector<float> s = solver_.average_strategy(x);
    for (int i = 0; i < n; ++i) r[size_t(i)] *= s[size_t(a) * size_t(n) + size_t(i)];
  }
  const CardMask bm = instance_mask(layout_, tree_.node(at.node).street, at.board);
  const auto& hands = solver_.hands(p);
  for (int i = 0; i < n; ++i)
    if (hands[size_t(i)].mask() & bm) r[size_t(i)] = 0.f;
  return r;
}

std::vector<Card> ValueEvaluator::board_cards(NodeRef at) const {
  const BoardInstance& bi = layout_.board(tree_.node(at.node).street, at.board);
  return std::vector<Card>(bi.cards.begin(), bi.cards.begin() + bi.num_cards);
}

std::vector<double> ValueEvaluator::matchups(const std::vector<float>& opp_reach, int p, CardMask board) const {
  const int o = 1 - p;
  const auto& oh = solver_.hands(o);
  const auto& th = solver_.hands(p);
  double total = 0;
  std::array<double, kNumCards> csum{};
  std::array<double, kNumCombos> by_combo{};
  for (size_t j = 0; j < oh.size(); ++j) {
    if (oh[j].mask() & board) continue;
    const double r = opp_reach[j];
    total += r;
    csum[oh[j].c1] += r;
    csum[oh[j].c2] += r;
    by_combo[size_t(combo_index(oh[j]))] = r;
  }
  std::vector<double> m(th.size(), 0.0);
  for (size_t i = 0; i < th.size(); ++i) {
    if (th[i].mask() & board) continue;
    const double v = total - csum[th[i].c1] - csum[th[i].c2] + by_combo[size_t(combo_index(th[i]))];
    m[i] = v > 0 ? v : 0.0;  // clamp the inclusion-exclusion's rounding below zero
  }
  return m;
}

const RiverTerminalIndex& ValueEvaluator::index(int p) {
  if (!rbs_) {
    const BoardInstance& root = layout_.board(tree_.config().initial_street, 0);
    const std::vector<Card> rb(root.cards.begin(), root.cards.begin() + root.num_cards);
    rbs_ = std::make_unique<RiverBoardSet>(enumerate_river_boards(
        rb, {solver_.hands(0), solver_.hands(1)}, {solver_.initial_weights(0), solver_.initial_weights(1)}, false,
        int(rb.size())));
  }
  if (!rix_[p]) {
    rix_[p] = std::make_unique<RiverTerminalIndex>(solver_.hands(p), solver_.hands(1 - p), rbs_->boards);
    publish_bytes();
  }
  return *rix_[p];
}

int ValueEvaluator::river_board(NodeRef at) const {
  const BoardInstance& bi = layout_.board(Street::kRiver, at.board);
  const uint16_t ub = rbs_->board_index(bi.cards[3], bi.cards[4]);
  if (ub == kNoRiverBoard) throw std::logic_error("ValueEvaluator: river board not enumerated");
  return int(ub);
}

void ValueEvaluator::eval(uint32_t node, int board, int p, const float* opp, double* out, bool store,
                          std::vector<double>* children) {
  const TreeNode& N = tree_.node(node);
  const int nt = nh_[p], no = nh_[1 - p];
  switch (N.kind) {
    case NodeKind::kFold: {
      // Rake (docs/design/rake.md, solver_common.cpp): the winner gets P / 2 - rake, the loser loses P / 2,
      // with P = starting pot + 2 x the folder's commit.
      double pay = tree_.payoff(node, p);
      const TreeConfig& cfg = tree_.config();
      if (cfg.raked() && pay > 0) pay -= cfg.rake_of(double(cfg.starting_pot + 2 * N.commit[N.player]));
      const std::vector<float> r(opp, opp + no);
      const std::vector<double> m = matchups(r, p, instance_mask(layout_, N.street, board));
      for (int i = 0; i < nt; ++i) out[i] = pay * m[size_t(i)];
      break;
    }
    case NodeKind::kShowdown: {
      // Raked: win (P/2 - rake), tie -rake/2, lose -P/2 = (P/2 - rake/2) x (win - lose reach) - rake/2 x
      // (all compatible opponent reach), as the engines evaluate it (solver_common.cpp).
      const TreeConfig& cfg = tree_.config();
      const double half_pot = tree_.payoff(node, p);  // P / 2
      const double rake = cfg.raked() ? cfg.rake_of(2 * half_pot) : 0.0;
      const RiverTerminalIndex& ix = index(p);
      std::vector<float> tmp(static_cast<size_t>(nt));
      showdown_sweep_f64(ix, river_board({node, board}), opp, float(half_pot - 0.5 * rake), tmp.data());
      if (rake > 0) {
        const std::vector<float> r(opp, opp + no);
        const std::vector<double> m = matchups(r, p, instance_mask(layout_, N.street, board));
        for (int i = 0; i < nt; ++i) out[i] = double(tmp[size_t(i)]) - 0.5 * rake * m[size_t(i)];
      } else {
        for (int i = 0; i < nt; ++i) out[i] = tmp[size_t(i)];
      }
      break;
    }
    case NodeKind::kChance: {
      const uint32_t child = tree_.children(node)[0];
      const auto [b0, b1] = layout_.child_boards(N.street, board);
      const ChanceOutcomes& oc = layout_.outcomes(N.street, board);
      std::vector<double> acc(size_t(nt), 0.0), v(static_cast<size_t>(nt));
      for (int cb = b0; cb < b1; ++cb) {
        eval(child, cb, p, opp, v.data(), store, nullptr);
        for (int i = 0; i < nt; ++i) acc[size_t(i)] += v[size_t(i)];
        for (const IsoChild& iso : oc.iso) {
          if (iso.rep != cb - b0) continue;
          const uint16_t* perm = perms_.get(p, iso.perm_id);
          for (int i = 0; i < nt; ++i) acc[size_t(i)] += v[perm[i]];
        }
      }
      const double k = chance_cards(N.street);
      for (int i = 0; i < nt; ++i) out[i] = acc[size_t(i)] / k;
      break;
    }
    case NodeKind::kDecision: {
      const auto kids = tree_.children(node);
      const int k = N.num_children, na = nh_[N.player];
      const std::vector<float> s = solver_.average_strategy({node, board});
      std::vector<double> ch(size_t(k) * size_t(nt));
      std::vector<float> r;
      for (int a = 0; a < k; ++a) {
        const float* sa = s.data() + size_t(a) * size_t(na);
        const float* child_opp = opp;
        if (N.player != p) {
          r.assign(opp, opp + no);
          for (int j = 0; j < no; ++j) r[size_t(j)] *= sa[j];
          child_opp = r.data();
        }
        eval(kids[a], board, p, child_opp, ch.data() + size_t(a) * size_t(nt), store, nullptr);
      }
      for (int i = 0; i < nt; ++i) {
        double v = 0;
        for (int a = 0; a < k; ++a) {
          const double c = ch[size_t(a) * size_t(nt) + size_t(i)];
          v += N.player == p ? double(s[size_t(a) * size_t(na) + size_t(i)]) * c : c;
        }
        out[i] = v;
      }
      if (children) *children = std::move(ch);
      break;
    }
  }
  if (store && N.street != Street::kRiver) {
    float* dst = upper_row(p, {node, board});
    for (int i = 0; i < nt; ++i) dst[i] = float(out[i]);
  }
}

NodeValues ValueEvaluator::node_values(NodeRef at, int p, unsigned what) {
  if (p < 0 || p > 1) throw std::invalid_argument("ValueEvaluator: bad player");
  NodeValues v;
  v.player = p;
  v.at = at;
  const int o = 1 - p, nt = nh_[p];
  const TreeNode& N = tree_.node(at.node);
  const std::vector<float> opp = reach(at, o);
  v.reach = reach(at, p);
  const CardMask bm = instance_mask(layout_, N.street, at.board);
  v.matchups = matchups(opp, p, bm);
  v.base = 0.5 * starting_pot_ + double(N.commit[p]);
  const bool actions = (what & kActionValues) && N.kind == NodeKind::kDecision && N.player == p;
  if (what & (kValues | kActionValues)) {
    const bool upper = N.street != Street::kRiver;
    v.ev.assign(size_t(nt), 0.f);
    v.weight.assign(size_t(nt), 0.f);
    if (upper) {
      // The last pass's profile (see the header): stored EV and weight rows; per-action rows are the children's
      // (the actor's action leaves the opponent's reach, and so the matchups, unchanged), rebased to this node.
      if (!has_values_) throw std::logic_error("ValueEvaluator: no value pass yet");
      const float* row = upper_row(p, at);
      const float* w = weight_row(p, at);
      for (int i = 0; i < nt; ++i) {
        v.ev[size_t(i)] = row[i] == kNoValue ? 0.f : row[i];
        v.weight[size_t(i)] = w[i];
      }
      if (actions) {
        const auto kids = tree_.children(at.node);
        v.action_ev.assign(kids.size() * size_t(nt), 0.f);
        v.action_weight.assign(kids.size() * size_t(nt), 0.f);
        for (size_t a = 0; a < kids.size(); ++a) {
          const double rebase = v.base - (0.5 * starting_pot_ + double(tree_.node(kids[a]).commit[p]));
          const float* cr = upper_row(p, {kids[a], at.board});
          const float* cw = weight_row(p, {kids[a], at.board});
          for (int i = 0; i < nt; ++i) {
            const size_t k = a * size_t(nt) + size_t(i);
            v.action_ev[k] = cr[i] == kNoValue ? 0.f : float(double(cr[i]) + rebase);
            v.action_weight[k] = cw[i];
          }
        }
      }
    } else {
      std::vector<double> cfv(static_cast<size_t>(nt)), ch;
      eval(at.node, at.board, p, opp.data(), cfv.data(), false, actions ? &ch : nullptr);
      auto to_ev = [&](double c, size_t i) {
        const double m = v.matchups[i];
        return m > 0 ? float(c / m + v.base) : 0.f;
      };
      for (int i = 0; i < nt; ++i) {
        v.ev[size_t(i)] = to_ev(cfv[size_t(i)], size_t(i));
        v.weight[size_t(i)] = float(double(v.reach[size_t(i)]) * v.matchups[size_t(i)]);
      }
      if (actions) {
        const std::vector<float> s = solver_.average_strategy(at);
        v.action_ev.resize(ch.size());
        v.action_weight.resize(ch.size());
        for (size_t a = 0; a < size_t(N.num_children); ++a)
          for (int i = 0; i < nt; ++i) {
            const size_t k = a * size_t(nt) + size_t(i);
            v.action_ev[k] = to_ev(ch[k], size_t(i));
            v.action_weight[k] = v.weight[size_t(i)] * s[k];
          }
      }
    }
    if (!(what & kValues)) {
      v.ev.clear();
      v.weight.clear();
    }
  }
  if (what & kEquity) {
    const RiverTerminalIndex& ix = index(p);
    const std::vector<Card> cards = board_cards(at);
    std::vector<double> acc(size_t(nt), 0.0);
    std::vector<float> tmp(static_cast<size_t>(nt));
    auto add = [&](int ub, double prob) {
      showdown_sweep_f64(ix, ub, opp.data(), 1.0f, tmp.data());
      for (int i = 0; i < nt; ++i) acc[size_t(i)] += prob * double(tmp[size_t(i)]);
    };
    if (cards.size() == 5) {
      add(river_board(at), 1.0);
    } else if (cards.size() == 4) {
      const double prob = 1.0 / double(kNumCards - 4 - 4);
      for (int r = 0; r < kNumCards; ++r)
        if (!(bm & card_bit(Card(r)))) add(rbs_->board_index(cards[3], Card(r)), prob);
    } else {
      const double prob = 2.0 / (double(kNumCards - 3 - 4) * double(kNumCards - 4 - 4));
      for (int t = 0; t < kNumCards; ++t) {
        if (bm & card_bit(Card(t))) continue;
        for (int r = t + 1; r < kNumCards; ++r)
          if (!(bm & card_bit(Card(r)))) add(rbs_->board_index(Card(t), Card(r)), prob);
      }
    }
    v.equity.resize(static_cast<size_t>(nt));
    for (int i = 0; i < nt; ++i) {
      const double m = v.matchups[size_t(i)];
      v.equity[size_t(i)] = m > 0 ? float(0.5 + 0.5 * acc[size_t(i)] / m) : 0.f;
    }
  }
  return v;
}

}  // namespace gs
