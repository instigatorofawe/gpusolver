// HuBackend queries (E1/E2 interim; E3 replaces resolve / navigate / line / node / chance / canonical_path
// with the full node_paths.md resolver: isomorphic cards, Pio ids, seat prefixes). Here: canonical engine
// paths to instances the engine solved directly, NodeView with every C1 field of v0.1 (nodeview.md), and
// fill_values(), the C5 value fields, which E3 keeps using.
#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "gpusolver/combos.hpp"
#include "session/hu_backend.hpp"

namespace gs::session {

namespace {

api::NodeKind kind_of(NodeKind k) {
  switch (k) {
    case NodeKind::kDecision: return api::NodeKind::kDecision;
    case NodeKind::kChance: return api::NodeKind::kChance;
    case NodeKind::kFold: return api::NodeKind::kTerminalFold;
    case NodeKind::kShowdown: return api::NodeKind::kTerminalShowdown;
  }
  return api::NodeKind::kDecision;
}
api::Street street_of(Street s) { return api::Street(int(s) + 1); }

std::array<uint8_t, 4> inverse(const std::array<uint8_t, 4>& p) {
  std::array<uint8_t, 4> q{};
  for (uint8_t s = 0; s < 4; ++s) q[p[s]] = s;
  return q;
}

// Solver hand h -> display combo index.
std::vector<int> display_combos(const std::vector<Hole>& hands, const std::array<uint8_t, 4>& suit_perm) {
  const auto inv = inverse(suit_perm);
  std::vector<int> out(hands.size());
  for (size_t h = 0; h < hands.size(); ++h) out[h] = combo_index(permute_suit(hands[h], inv));
  return out;
}

}  // namespace

std::optional<NodeRef> HuBackend::find(const std::string& path, api::Status& st) const {
  st = {};
  if (path.empty() || path == "-") return NodeRef{0, 0};
  size_t pos = 0;
  std::optional<NodeRef> at;
  while (pos <= path.size()) {
    const size_t end = std::min(path.find('/', pos), path.size());
    at = solver_->find(std::string_view(path).substr(0, end));
    if (!at) {
      const std::string tok = path.substr(pos, end - pos);
      st = {tok.empty() ? api::Code::kInvalidArgument : api::Code::kNotFound,
            tok.empty() ? "empty step in path" : "no such action or solved card here: " + tok, tok};
      return std::nullopt;
    }
    pos = end + 1;
  }
  return at;
}

PathResolution HuBackend::resolve(const std::string& path) {
  PathResolution r;
  const auto at = find(path, r.status);
  if (!at) return r;
  r.display_path = solver_->path(*at);
  r.resolved_path = r.display_path;
  return r;
}

std::string HuBackend::canonical_path(const std::string& any_form, api::Status& out) {
  const auto at = find(any_form, out);
  return at ? solver_->path(*at) : std::string();
}

api::NodeHeader HuBackend::header(NodeRef at) const {
  const ActionTree& T = *tree_;
  const TreeNode& N = T.node(at.node);
  api::NodeHeader h;
  h.path = solver_->path(at);
  h.kind = kind_of(N.kind);
  h.street = street_of(N.street);
  h.actor = N.kind == NodeKind::kDecision ? int(N.player) : -1;
  const BoardInstance& bi = solver_->layout().board(N.street, at.board);
  for (int k = 0; k < bi.num_cards; ++k) h.board.push_back(bi.cards[size_t(k)]);
  h.pot = T.pot(at.node);
  const int32_t eff = T.config().effective_stack;
  for (int s = 0; s < 2; ++s) {
    h.stacks.push_back(eff - N.commit[size_t(s)]);
    h.committed.push_back(std::llround(spot_.start_committed[size_t(s)] + N.commit[size_t(s)]));
  }
  // Pio id: "r:0" then c / f / b<cumulative commit> per action and the dealt cards (node_paths.md §3).
  {
    std::vector<std::string> toks;
    uint32_t n = at.node;
    int b = at.board;
    while (T.node(n).parent >= 0) {
      const TreeNode& C = T.node(n);
      const uint32_t par = uint32_t(C.parent);
      const TreeNode& P = T.node(par);
      if (P.kind == NodeKind::kChance) {
        const BoardInstance& cb = solver_->layout().board(C.street, b);
        toks.push_back(card_string(cb.cards[size_t(cb.num_cards - 1)]));
        b = solver_->layout().parent_board(C.street, b);
      } else {
        const ActionKind k = C.action.kind;
        toks.push_back(k == ActionKind::kFold ? "f"
                       : (k == ActionKind::kCheck || k == ActionKind::kCall)
                           ? "c"
                           : "b" + std::to_string(C.commit[P.player]));
      }
      n = par;
    }
    h.pio_id = "r:0";
    for (auto it = toks.rbegin(); it != toks.rend(); ++it) h.pio_id += ":" + *it;
  }
  if (N.kind == NodeKind::kDecision) {
    // Street-start commitments: the first node of this street on the path (the root or a chance child).
    uint32_t s0 = at.node;
    while (T.node(s0).parent >= 0 && T.node(uint32_t(T.node(s0).parent)).kind == NodeKind::kDecision &&
           T.node(uint32_t(T.node(s0).parent)).street == N.street)
      s0 = uint32_t(T.node(s0).parent);
    const int a = N.player, o = 1 - a;
    const int64_t own = N.commit[size_t(a)] - T.node(s0).commit[size_t(a)];
    const int64_t opp = N.commit[size_t(o)] - T.node(s0).commit[size_t(o)];
    const int64_t to_call = opp - own;
    const double pot_now = double(h.pot);
    for (int k = 0; k < N.num_children; ++k) {
      const uint32_t c = T.children(at.node)[size_t(k)];
      const Action A = T.node(c).action;
      api::Action x;
      x.seat = a;
      x.total_commit = T.node(c).commit[size_t(a)];
      x.token = to_string(A);
      switch (A.kind) {
        case ActionKind::kFold:
          x.kind = api::ActionKind::kFold;
          x.street_to = own;
          x.pio_token = "f";
          x.label = "Fold";
          break;
        case ActionKind::kCheck:
          x.kind = api::ActionKind::kCheck;
          x.street_to = own;
          x.pio_token = "c";
          x.label = "Check";
          break;
        case ActionKind::kCall:
          x.kind = api::ActionKind::kCall;
          x.street_to = opp;
          x.pio_token = "c";
          x.label = "Call";
          break;
        default: {
          x.kind = A.kind == ActionKind::kBet     ? api::ActionKind::kBet
                   : A.kind == ActionKind::kRaise ? api::ActionKind::kRaise
                                                  : api::ActionKind::kAllIn;
          x.street_to = A.amount;
          x.pio_token = "b" + std::to_string(x.total_commit);
          x.label = (A.kind == ActionKind::kBet     ? "Bet "
                     : A.kind == ActionKind::kRaise ? "Raise to "
                                                    : "All-in ") +
                    std::to_string(A.amount);
          // bet: size / pot before; raise: raise-to / pot after calling (gui.md §2.13)
          x.pot_fraction = to_call > 0 ? double(A.amount) / (pot_now + double(to_call))
                                       : double(A.amount - own) / pot_now;
          const double f = x.pot_fraction;
          x.bucket = x.kind == api::ActionKind::kAllIn ? api::SizeBucket::kAllIn
                     : f < 0.40                        ? api::SizeBucket::kSmall
                     : f <= 0.80                       ? api::SizeBucket::kMedium
                     : f <= 1.25                       ? api::SizeBucket::kLarge
                                                       : api::SizeBucket::kOverbet;
        }
      }
      h.actions.push_back(std::move(x));
    }
    // Range frequencies (combo frequency: reach-weighted, nodeview.md §4).
    const std::vector<float> r = values_->reach(at, a);
    const std::vector<float> st = solver_->average_strategy(at);
    const size_t n = r.size();
    double tot = 0;
    std::vector<double> f(size_t(N.num_children), 0.0);
    for (size_t i = 0; i < n; ++i) {
      tot += r[i];
      for (int k = 0; k < N.num_children; ++k) f[size_t(k)] += double(r[i]) * st[size_t(k) * n + i];
    }
    for (double& x : f) x = tot > 0 ? x / tot : 0.0;
    h.action_freq = std::move(f);
  }
  return h;
}

api::LineResult HuBackend::line(const std::string& path) {
  api::LineResult r;
  const auto at = find(path, r.status);
  if (!at) return r;
  std::vector<NodeRef> chain;
  {
    uint32_t n = at->node;
    int b = at->board;
    chain.push_back(*at);
    while (tree_->node(n).parent >= 0) {
      const uint32_t par = uint32_t(tree_->node(n).parent);
      if (tree_->node(par).kind == NodeKind::kChance) b = solver_->layout().parent_board(tree_->node(n).street, b);
      n = par;
      chain.push_back({n, b});
    }
    std::reverse(chain.begin(), chain.end());
  }
  for (size_t k = 0; k < chain.size(); ++k) {
    api::NodeHeader h = header(chain[k]);
    if (k + 1 < chain.size() && tree_->node(chain[k].node).kind == NodeKind::kDecision) {
      const auto kids = tree_->children(chain[k].node);
      h.taken = int32_t(std::find(kids.begin(), kids.end(), chain[k + 1].node) - kids.begin());
    }
    r.nodes.push_back(std::move(h));
  }
  return r;
}

api::NodeView HuBackend::node(const api::NodeQuery& q) {
  api::NodeView v;
  const auto at = find(q.path, v.status);
  if (!at) return v;
  const TreeNode& N = tree_->node(at->node);
  v.header = header(*at);
  for (int s = 0; s < 2; ++s) v.seats.push_back({s, spot_.seat_ids[size_t(s)], spot_.roles[size_t(s)]});
  v.resolved_path = v.header.path;
  v.iteration = solver_->iterations();
  v.values_iteration = values_iteration();
  v.values_stale = v.values_iteration > 0 && v.values_iteration < v.iteration;
  const std::array<uint8_t, 4> id{0, 1, 2, 3};
  v.present.assign(2 * api::kNumCombos, 0);
  if (q.fields & api::kReach) v.reach.assign(2 * api::kNumCombos, 0.f);
  for (int s = 0; s < 2; ++s) {
    const std::vector<float> r = values_->reach(*at, s);
    const std::vector<int> d = display_combos(solver_->hands(s), id);
    double combos = 0;
    for (size_t h = 0; h < r.size(); ++h) {
      const size_t c = size_t(s) * api::kNumCombos + size_t(d[h]);
      v.present[c] = r[h] > 0 ? 1 : 0;
      if (q.fields & api::kReach) v.reach[c] = r[h];
      combos += r[h];
    }
    v.seat_combos.push_back(combos);
  }
  if (N.kind == NodeKind::kDecision) {
    const int a = N.player, k = N.num_children;
    const std::vector<float> r = values_->reach(*at, a);
    const std::vector<float> st = solver_->average_strategy(*at);
    const std::vector<int> d = display_combos(solver_->hands(a), id);
    const size_t n = r.size();
    if (q.fields & api::kStrategy) v.strategy.assign(size_t(k) * api::kNumCombos, 0.f);
    v.action_combos.assign(size_t(k), 0.0);
    for (int x = 0; x < k; ++x)
      for (size_t h = 0; h < n; ++h) {
        const float s = st[size_t(x) * n + h];
        if (q.fields & api::kStrategy) v.strategy[size_t(x) * api::kNumCombos + size_t(d[h])] = r[h] > 0 ? s : 0.f;
        v.action_combos[size_t(x)] += double(r[h]) * s;
      }
    v.action_freq = v.header.action_freq;
  }
  fill_values(*at, q.fields, q.allow_stale_values, v, id);
  return v;
}

void HuBackend::fill_values(NodeRef at, uint32_t fields, bool allow_stale, api::NodeView& v,
                            const std::array<uint8_t, 4>& suit_perm) {
  bool want_values = fields & (api::kValues | api::kActionValues);
  const bool want_eq = fields & api::kEquity, want_m = fields & api::kMatchups;
  if (want_values && !allow_stale &&
      (!values_->has_values() || values_->values_iteration() < solver_->iterations()))
    value_pass();
  // No pass yet (and stale values allowed): the EV vectors stay empty (nodeview.md §6). Equity and
  // matchups depend only on reach and are always current.
  if (!values_->has_values()) {
    want_values = false;
    fields &= ~uint32_t(api::kValues | api::kActionValues);
  }
  if (!want_values && !want_eq && !want_m) return;
  const TreeNode& N = tree_->node(at.node);
  const bool river = N.street == Street::kRiver;
  // River instances are evaluated now from the current profile; flop / turn ones come from the last pass.
  v.values_iteration = river && want_values ? solver_->iterations() : values_iteration();
  v.values_stale = v.values_iteration > 0 && v.values_iteration < solver_->iterations();
  v.values_estimated = false;
  unsigned what = (fields & api::kValues ? ValueEvaluator::kValues : 0u) |
                  (fields & api::kActionValues ? ValueEvaluator::kActionValues : 0u) |
                  (want_eq ? ValueEvaluator::kEquity : 0u);
  const size_t C = api::kNumCombos;
  if (fields & api::kValues) v.ev.assign(2 * C, 0.f);
  if (want_eq) v.equity.assign(2 * C, 0.f);
  if (want_m) v.matchups.assign(2 * C, 0.f);
  if (fields & api::kValues) v.seat_ev.assign(2, 0.0);
  if (want_eq) v.seat_equity.assign(2, 0.0);
  for (int s = 0; s < 2; ++s) {
    const bool actor = N.kind == NodeKind::kDecision && N.player == s;
    const NodeValues nv = values_->node_values(at, s, actor ? what : (what & ~unsigned(ValueEvaluator::kActionValues)));
    const std::vector<int> d = display_combos(solver_->hands(s), suit_perm);
    const size_t n = d.size();
    for (size_t h = 0; h < n; ++h) {
      const size_t c = size_t(s) * C + size_t(d[h]);
      if (!nv.ev.empty()) v.ev[c] = nv.ev[h];
      if (!nv.equity.empty()) v.equity[c] = nv.equity[h];
      if (want_m) v.matchups[c] = float(nv.matchups[h]);
    }
    const RangeValues rv = range_values(nv);
    if (fields & api::kValues) v.seat_ev[size_t(s)] = rv.ev;
    if (want_eq) v.seat_equity[size_t(s)] = rv.equity;
    if (actor && !nv.action_ev.empty()) {
      // Weights of the values' own profile (the pass's at flop / turn nodes), so a stale read averages the
      // pass's action EVs with the pass's frequencies.
      const int k = N.num_children;
      v.action_ev.assign(size_t(k) * C, 0.f);
      v.action_ev_avg.assign(size_t(k), 0.0);
      for (int a = 0; a < k; ++a) {
        double num = 0, den = 0;
        for (size_t h = 0; h < n; ++h) {
          const float e = nv.action_ev[size_t(a) * n + h];
          v.action_ev[size_t(a) * C + size_t(d[h])] = e;
          const double w = nv.action_weight[size_t(a) * n + h];
          num += w * e;
          den += w;
        }
        v.action_ev_avg[size_t(a)] = den > 0 ? num / den : 0.0;
      }
    }
  }
}

api::NavResult HuBackend::navigate(const api::NodeQuery& q) {
  api::NavResult r;
  r.node = node(q);
  r.status = r.node.status;
  if (r.status.ok() && q.with_line) {
    api::LineResult l = line(q.path);
    r.status = l.status;
    r.line = std::move(l.nodes);
  }
  return r;
}

api::ChanceView HuBackend::chance(const std::string& path) {
  api::ChanceView v;
  v.path = path;
  const auto at = find(path, v.status);
  if (!at) return v;
  const TreeNode& N = tree_->node(at->node);
  if (N.kind != NodeKind::kChance) {
    v.status = {api::Code::kInvalidArgument, "not a chance node", path};
    return v;
  }
  v.path = solver_->path(*at);
  v.street = street_of(Street(int(N.street) + 1));
  const TreeLayout& L = solver_->layout();
  const BoardInstance& bi = L.board(N.street, at->board);
  CardMask dead = 0;
  for (int k = 0; k < bi.num_cards; ++k) dead |= card_bit(bi.cards[size_t(k)]);
  const ChanceOutcomes& oc = L.outcomes(N.street, at->board);
  for (int c = 0; c < kNumCards; ++c) {
    api::CardOutcome o;
    o.card = c;
    if (dead & card_bit(Card(c))) {
      o.state = api::CardState::kDead;
    } else if (std::find(oc.dealt.begin(), oc.dealt.end(), Card(c)) != oc.dealt.end()) {
      o.state = api::CardState::kDealt;
      o.representative = c;
    } else {
      for (const IsoChild& iso : oc.iso)
        if (iso.card == Card(c)) {
          o.state = api::CardState::kIsomorphic;
          o.representative = oc.dealt[iso.rep];
        }
    }
    v.cards.push_back(o);
  }
  return v;
}

api::SaveResult HuBackend::save(const std::string& file, api::SaveMode mode, const SaveContext& ctx) {
  api::SaveResult r;
  r.status = {api::Code::kUnsupported, "saving gs.sol/1 arrives with E7a", ""};
  return r;
}

}  // namespace gs::session
