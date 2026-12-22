#include "gpusolver/solver.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <string>

namespace gs {

DiscountFactors discount_factors(const DcfrParams& p, uint32_t t) {
  // Largest power of 4 <= t (0 for t = 0): 0, 1, 1, 1, 4, ..., 4, 16, ...
  const uint32_t p4 = t == 0 ? 0u : 1u << ((31 - std::countl_zero(t)) & ~1);
  const double ta = t > 0 ? double(t - 1) : 0.0;
  const double tg = double(p.reset_at_powers_of_4 ? t - p4 : t);
  // pfs computes t^1.5 as t * sqrt(t) and the cube with powi; use the same forms for the defaults so the
  // f32 factors are bit-identical.
  const double pa = p.alpha == 1.5 ? ta * std::sqrt(ta) : std::pow(ta, p.alpha);
  const double pb = std::pow(ta, p.beta);
  const double g = tg / (tg + 1.0);
  const double pg = p.gamma == 3.0 ? g * g * g : std::pow(g, p.gamma);
  return {float(pa / (pa + 1.0)), float(pb / (pb + 1.0)), float(pg)};
}

double average_weight(const DcfrParams& p, uint32_t t) {
  double w = 0;
  for (uint32_t i = 0; i < t; ++i) w = w * double(discount_factors(p, i).gamma) + 1;
  return w;
}

bool valid_average_start(const DcfrParams& p, uint32_t t) {
  return t == 0 || discount_factors(p, t).gamma == 0.f;
}

double Solver::exploitability() {
  const auto br = best_response_values();
  if (!tree().config().raked()) return 0.5 * (br[0] + br[1]);
  const auto cur = current_values();
  return 0.5 * ((br[0] - cur[0]) + (br[1] - cur[1]));
}

void Solver::set_locks(const std::vector<NodeLock>& locks) {
  if (!locks.empty()) throw std::logic_error(std::string(backend()) + ": node locking is not supported");
}

double Solver::exploitability_pct() { return 100.0 * exploitability() / tree().config().starting_pot; }

std::vector<float> Solver::average_strategy(NodeRef at) const {
  const TreeNode& n = tree().node(at.node);
  std::vector<float> out(size_t(n.num_children) * size_t(num_hands(n.player)));
  average_strategy(at, out.data());
  return out;
}

std::vector<std::string> Solver::action_tokens(uint32_t node) const {
  std::vector<std::string> t;
  for (int a = 0; a < tree().node(node).num_children; ++a) t.push_back(to_string(tree().action(node, a)));
  return t;
}

std::optional<NodeRef> Solver::find(std::string_view path) const {
  const ActionTree& tr = tree();
  const TreeLayout& L = layout();
  NodeRef cur{0, 0};
  if (path.empty() || path == "-") return cur;
  size_t pos = 0;
  while (pos <= path.size()) {
    const size_t end = std::min(path.find('/', pos), path.size());
    const std::string_view tok = path.substr(pos, end - pos);
    pos = end + 1;
    const TreeNode& n = tr.node(cur.node);
    if (n.kind == NodeKind::kChance) {
      if (tok.size() != 3 || tok[0] != 'D') return std::nullopt;
      const auto card = parse_card(tok.substr(1));
      if (!card) return std::nullopt;
      const uint32_t child = tr.children(cur.node)[0];
      const Street cs = tr.node(child).street;
      const auto [b0, b1] = L.child_boards(n.street, cur.board);
      int found = -1;
      for (int cb = b0; cb < b1 && found < 0; ++cb) {
        const BoardInstance& bi = L.board(cs, cb);
        if (bi.cards[bi.num_cards - 1] == *card) found = cb;
      }
      if (found < 0) return std::nullopt;
      cur = {child, found};
    } else if (n.kind == NodeKind::kDecision) {
      int found = -1;
      for (int a = 0; a < n.num_children && found < 0; ++a)
        if (to_string(tr.action(cur.node, a)) == tok) found = a;
      if (found < 0) return std::nullopt;
      cur = {tr.children(cur.node)[found], cur.board};
    } else {
      return std::nullopt;
    }
  }
  return cur;
}

std::string Solver::path(NodeRef at) const {
  const ActionTree& tr = tree();
  const TreeLayout& L = layout();
  std::vector<std::string> toks;
  uint32_t node = at.node;
  int board = at.board;
  while (tr.node(node).parent >= 0) {
    const TreeNode& n = tr.node(node);
    const uint32_t parent = uint32_t(n.parent);
    if (tr.node(parent).kind == NodeKind::kChance) {
      const BoardInstance& bi = L.board(n.street, board);
      toks.push_back("D" + card_string(bi.cards[bi.num_cards - 1]));
      board = L.parent_board(n.street, board);
    } else {
      toks.push_back(to_string(n.action));
    }
    node = parent;
  }
  if (toks.empty()) return "-";
  std::string s;
  for (auto it = toks.rbegin(); it != toks.rend(); ++it) {
    if (!s.empty()) s += '/';
    s += *it;
  }
  return s;
}

std::vector<NodeRef> Solver::decision_instances() const {
  std::vector<NodeRef> out;
  for (uint32_t i = 0; i < tree().size(); ++i) {
    const TreeNode& n = tree().node(i);
    if (n.kind != NodeKind::kDecision) continue;
    for (int b = 0; b < layout().num_boards(n.street); ++b) out.push_back({i, b});
  }
  return out;
}

}  // namespace gs
