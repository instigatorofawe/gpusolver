#include "nav/navigator.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <stdexcept>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_categories.hpp"
#include "gpusolver/tree_layout.hpp"
#include "nav/reach_mass.hpp"

namespace gs::nav {

namespace {

constexpr std::array<uint8_t, 4> kIdentity{0, 1, 2, 3};

api::Street api_street(Street s) { return api::Street(int(s) + 1); }

api::NodeKind api_kind(NodeKind k) {
  switch (k) {
    case NodeKind::kDecision: return api::NodeKind::kDecision;
    case NodeKind::kChance: return api::NodeKind::kChance;
    case NodeKind::kFold: return api::NodeKind::kTerminalFold;
    case NodeKind::kShowdown: return api::NodeKind::kTerminalShowdown;
  }
  return api::NodeKind::kDecision;
}

std::array<uint8_t, 4> inverse(const std::array<uint8_t, 4>& p) {
  std::array<uint8_t, 4> inv{};
  for (int s = 0; s < 4; ++s) inv[p[s]] = uint8_t(s);
  return inv;
}

// Solved combo index of display combo `c` under `perm` (display suit -> solved suit).
inline int solved_combo(int c, const std::array<uint8_t, 4>& perm) {
  if (perm == kIdentity) return c;
  return combo_index(permute_suit(combo_hole(c), perm));
}

bool valid_seat_id(std::string_view s) {
  if (s.empty() || !std::isalpha(static_cast<unsigned char>(s[0]))) return false;
  for (char c : s)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '+') return false;
  return true;
}
// act := "F" | "X" | "C" | ("B" | "R" | "A") chips ; chips := "0" | [1-9][0-9]{0,14}
bool valid_act(std::string_view a) {
  if (a == "F" || a == "X" || a == "C") return true;
  if (a.size() < 2 || (a[0] != 'B' && a[0] != 'R' && a[0] != 'A')) return false;
  const std::string_view d = a.substr(1);
  if (d.size() > 15) return false;
  if (d.size() > 1 && d[0] == '0') return false;
  return std::all_of(d.begin(), d.end(), [](char c) { return c >= '0' && c <= '9'; });
}

int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
std::string percent_decode(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    // '+' stays literal: seat ids may contain it ("UTG+1").
    if (s[i] == '%' && i + 2 < s.size() && hex_val(s[i + 1]) >= 0 && hex_val(s[i + 2]) >= 0) {
      out.push_back(char(hex_val(s[i + 1]) * 16 + hex_val(s[i + 2])));
      i += 2;
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

std::vector<std::string> split(std::string_view s, char sep, std::vector<size_t>* offsets = nullptr) {
  std::vector<std::string> out;
  size_t p = 0;
  for (;;) {
    const size_t q = s.find(sep, p);
    const size_t e = q == std::string_view::npos ? s.size() : q;
    out.emplace_back(s.substr(p, e - p));
    if (offsets) offsets->push_back(p);
    if (q == std::string_view::npos) break;
    p = q + 1;
  }
  return out;
}

// line_freq of every state of a walk (E9, gui_contracts.md §4.3): M(state) / M(root) x the probability of
// every deal above the state, M = joint reach mass (reach_mass.hpp). 1 at the root.
std::vector<double> line_freqs(const ActionTree& tree, const Walk& w,
                               const std::vector<std::array<std::vector<float>, 2>>& reach) {
  std::vector<double> out(w.size(), 0.0);
  const double root = joint_reach_mass(reach[0][0].data(), reach[0][1].data());
  double chance = 1;
  for (size_t i = 0; i < w.size(); ++i) {
    const double m = joint_reach_mass(reach[i][0].data(), reach[i][1].data());
    out[i] = root > 0 ? m / root * chance : 0;
    if (tree.node(w.nodes[i]).kind == NodeKind::kChance) chance /= deal_outcomes(w.display_boards[i].size());
  }
  return out;
}

}  // namespace

api::SizeBucket size_bucket(api::ActionKind kind, double f) {
  switch (kind) {
    case api::ActionKind::kAllIn: return api::SizeBucket::kAllIn;
    case api::ActionKind::kBet:
    case api::ActionKind::kRaise:
      return f < 0.40 ? api::SizeBucket::kSmall
             : f <= 0.80 ? api::SizeBucket::kMedium
             : f <= 1.25 ? api::SizeBucket::kLarge
                         : api::SizeBucket::kOverbet;
    default: return api::SizeBucket::kNone;
  }
}

// ---------------------------------------------------------------------------------------------------------
// RootValueSource
// ---------------------------------------------------------------------------------------------------------
void RootValueSource::refresh(uint32_t iteration) {
  root_ = solver_->root_values();
  iteration_ = iteration > 0 ? iteration : std::max<uint32_t>(1, solver_->iterations());
  have_ = true;
}

bool RootValueSource::values(NodeRef at, InstanceValues& out) {
  if (!have_ || at.node != 0 || at.board != 0) return false;
  out.ev = root_.ev;
  out.equity = root_.equity;
  out.action_ev.clear();
  return true;
}

// ---------------------------------------------------------------------------------------------------------
// Navigator
// ---------------------------------------------------------------------------------------------------------
Navigator::Navigator(const ActionTree& tree, std::vector<Card> root_board, std::array<std::vector<Hole>, 2> hands,
                     std::array<std::vector<float>, 2> weights, bool use_isomorphism, SpotMeta meta,
                     const Solver* solver)
    : tree_(&tree),
      root_board_(std::move(root_board)),
      hands_(std::move(hands)),
      weights_(std::move(weights)),
      iso_(use_isomorphism),
      meta_(std::move(meta)),
      solver_(solver) {
  if (root_board_.size() < 3 || root_board_.size() > 5) throw std::invalid_argument("navigator: board of 3-5 cards");
  for (int p = 0; p < 2; ++p) {
    if (hands_[p].size() != weights_[p].size()) throw std::invalid_argument("navigator: hands / weights size");
    hidx_[p] = hand_index_map(hands_[p]);
  }
  if (solver_ && &solver_->tree() != tree_) throw std::invalid_argument("navigator: solver built on another tree");
  street_base_.assign(tree.size(), {0, 0});
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const TreeNode& n = tree.node(i);
    if (n.parent < 0 || tree.node(uint32_t(n.parent)).kind == NodeKind::kChance) {
      street_base_[i] = n.commit;
    } else {
      if (uint32_t(n.parent) >= i) throw std::logic_error("navigator: tree is not in parent-first order");
      street_base_[i] = street_base_[uint32_t(n.parent)];
    }
  }
}

Navigator::Navigator(const Solver& solver, std::vector<Card> root_board, bool use_isomorphism, SpotMeta meta)
    : Navigator(solver.tree(), std::move(root_board), {solver.hands(0), solver.hands(1)},
                {solver.initial_weights(0), solver.initial_weights(1)}, use_isomorphism, std::move(meta), &solver) {}

const ChanceOutcomes& Navigator::outcomes(const Walk& w, size_t state) const {
  const TreeNode& n = tree_->node(w.nodes[state]);
  if (solver_) return solver_->layout().outcomes(n.street, w.boards[state]);
  std::lock_guard lk(memo_mu_);
  auto& slot = memo_[w.solved_boards[state]];
  if (!slot)
    slot = std::make_unique<ChanceOutcomes>(
        next_card_outcomes(w.solved_boards[state], hands_, weights_, iso_, int(root_board_.size())));
  return *slot;
}

int Navigator::child_board(const Walk& w, size_t state, Card solved) const {
  if (!solver_) return -1;
  const TreeLayout& L = solver_->layout();
  const TreeNode& n = tree_->node(w.nodes[state]);
  const Street cs = Street(int(n.street) + 1);
  const auto [b0, b1] = L.child_boards(n.street, w.boards[state]);
  for (int cb = b0; cb < b1; ++cb) {
    const BoardInstance& bi = L.board(cs, cb);
    if (bi.cards[bi.num_cards - 1] == solved) return cb;
  }
  throw std::logic_error("navigator: dealt card has no board instance");
}

void Navigator::push_action(Walk& w, int a) const {
  const uint32_t node = w.nodes.back();
  w.nodes.push_back(tree_->children(node)[size_t(a)]);
  w.boards.push_back(w.boards.back());
  w.perms.push_back(w.perms.back());
  w.display_boards.push_back(w.display_boards.back());
  w.solved_boards.push_back(w.solved_boards.back());
  Step s;
  s.action = a;
  w.steps.push_back(s);
}

bool Navigator::deal(Walk& w, Card display, const std::string& tok, api::Status& err) const {
  const size_t last = w.size() - 1;
  const auto& db = w.display_boards[last];
  if (std::find(db.begin(), db.end(), display) != db.end()) {
    err = {api::Code::kNotFound, "card " + card_string(display) + " is already dealt", tok};
    return false;
  }
  const std::array<uint8_t, 4> perm = w.perms[last];
  const Card c = permute_suit(display, perm);
  const ChanceOutcomes& co = outcomes(w, last);
  Card rep = kNoCard;
  for (Card x : co.dealt)
    if (x == c) rep = c;
  if (rep == kNoCard)
    for (const IsoChild& ic : co.iso)
      if (ic.card == c) rep = co.dealt[ic.rep];
  if (rep == kNoCard) {
    err = {api::Code::kNotFound, "card " + card_string(display) + " cannot be dealt here", tok};
    return false;
  }
  std::array<uint8_t, 4> np = perm;
  if (rep != c) {
    const auto sw = suit_swap(suit_of(c), suit_of(rep));
    for (int s = 0; s < 4; ++s) np[s] = sw[perm[s]];
  }
  const int nb = child_board(w, last, rep);
  w.nodes.push_back(tree_->children(w.nodes[last])[0]);
  w.boards.push_back(nb);
  w.perms.push_back(np);
  auto d2 = db;
  d2.push_back(display);
  auto s2 = w.solved_boards[last];
  s2.push_back(rep);
  w.display_boards.push_back(std::move(d2));
  w.solved_boards.push_back(std::move(s2));
  Step st;
  st.deal = true;
  st.display = display;
  st.solved = rep;
  w.steps.push_back(st);
  return true;
}

std::optional<Walk> Navigator::walk(const std::string& any, api::Status& err) const {
  err = {};
  static constexpr std::string_view kLink = "isolver://";
  if (std::string_view(any).substr(0, kLink.size()) == kLink) {
    const size_t q = any.find('?');
    std::string path = "-";
    if (q != std::string::npos)
      for (const std::string& kv : split(std::string_view(any).substr(q + 1), '&'))
        if (kv.rfind("path=", 0) == 0) path = percent_decode(kv.substr(5));
    if (path.rfind("isolver:", 0) == 0) {
      err = {api::Code::kInvalidArgument, "nested link", path};
      return std::nullopt;
    }
    return walk(path.empty() ? std::string("-") : path, err);
  }
  if (any.rfind("r:", 0) == 0) return walk_pio(any, err);
  auto w = walk_canonical(any, err);
  if (w || any.find('/') != std::string::npos) return w;
  // A Pio id without its optional "r:0" prefix ("c:b18", "c").
  api::Status perr;
  auto pw = walk_pio(any, perr);
  if (pw) {
    err = {};
    return pw;
  }
  return std::nullopt;
}

std::optional<Walk> Navigator::walk_canonical(const std::string& p, api::Status& err) const {
  Walk w;
  w.nodes = {0};
  w.boards = {solver_ ? 0 : -1};
  w.perms = {kIdentity};
  w.display_boards = {root_board_};
  w.solved_boards = {root_board_};
  if (p.empty() || p == "-") return w;
  std::vector<size_t> offs;
  const auto toks = split(p, '/', &offs);
  for (size_t t = 0; t < toks.size(); ++t) {
    const std::string& tok = toks[t];
    if (tok.empty()) {
      err = {api::Code::kInvalidArgument, "empty path step", std::to_string(offs[t])};
      return std::nullopt;
    }
    const uint32_t node = w.nodes.back();
    const TreeNode& n = tree_->node(node);
    if (tok[0] == 'D' && tok.find(':') == std::string::npos) {  // "D8d"; "DEALER:X" is a seat prefix
      const auto cards = parse_cards(std::string_view(tok).substr(1));
      bool lower_ok = true;  // canonical cards: rank upper case, suit lower case
      for (size_t i = 1; i < tok.size(); i += 2)
        lower_ok = lower_ok && !std::islower(static_cast<unsigned char>(tok[i])) &&
                   (i + 1 >= tok.size() || std::islower(static_cast<unsigned char>(tok[i + 1])));
      if (!cards || cards->empty() || !lower_ok) {
        err = {api::Code::kInvalidArgument, "malformed card step", tok};
        return std::nullopt;
      }
      if (n.kind != NodeKind::kChance) {
        err = {api::Code::kNotFound, "no chance node here", tok};
        return std::nullopt;
      }
      if (cards->size() != 1) {
        err = {api::Code::kNotFound, "one card per chance node", tok};
        return std::nullopt;
      }
      if (!deal(w, (*cards)[0], tok, err)) return std::nullopt;
      continue;
    }
    std::string_view act = tok;
    std::string_view seat;
    if (const size_t colon = tok.find(':'); colon != std::string::npos) {
      seat = std::string_view(tok).substr(0, colon);
      act = std::string_view(tok).substr(colon + 1);
      if (!valid_seat_id(seat)) {
        err = {api::Code::kInvalidArgument, "malformed seat id", tok};
        return std::nullopt;
      }
    }
    if (!valid_act(act)) {
      err = {api::Code::kInvalidArgument, "malformed action", tok};
      return std::nullopt;
    }
    if (n.kind != NodeKind::kDecision) {
      err = {api::Code::kNotFound, n.kind == NodeKind::kChance ? "expected a dealt card" : "path continues past a terminal node",
             tok};
      return std::nullopt;
    }
    if (!seat.empty() && seat != meta_.seats[n.player].id) {
      err = {api::Code::kInvalidArgument, "seat " + std::string(seat) + " is not the actor", tok};
      return std::nullopt;
    }
    int found = -1;
    for (int a = 0; a < n.num_children && found < 0; ++a)
      if (to_string(tree_->action(node, a)) == act) found = a;
    if (found < 0) {
      err = {api::Code::kNotFound, "no such action here", tok};
      return std::nullopt;
    }
    push_action(w, found);
  }
  return w;
}

std::optional<Walk> Navigator::walk_pio(const std::string& p_in, api::Status& err) const {
  Walk w;
  w.nodes = {0};
  w.boards = {solver_ ? 0 : -1};
  w.perms = {kIdentity};
  w.display_boards = {root_board_};
  w.solved_boards = {root_board_};
  std::string_view p = p_in;
  if (p == "r:0" || p.empty()) return w;
  if (p.substr(0, 4) == "r:0:") p = p.substr(4);
  else if (p.substr(0, 2) == "r:") {
    err = {api::Code::kInvalidArgument, "node ids in the r:0 form start with r:0", std::string(p.substr(0, 3))};
    return std::nullopt;
  }
  std::vector<size_t> offs;
  const auto toks = split(p, ':', &offs);
  for (size_t t = 0; t < toks.size(); ++t) {
    const std::string& tok = toks[t];
    if (tok.empty()) {
      err = {api::Code::kInvalidArgument, "empty node id token", std::to_string(offs[t])};
      return std::nullopt;
    }
    const uint32_t node = w.nodes.back();
    const TreeNode& n = tree_->node(node);
    if (n.kind == NodeKind::kChance) {
      const auto c = parse_card(tok);
      if (!c) {
        err = {api::Code::kNotFound, "expected a dealt card", tok};
        return std::nullopt;
      }
      if (!deal(w, *c, tok, err)) return std::nullopt;
      continue;
    }
    if (n.kind != NodeKind::kDecision) {
      err = {api::Code::kNotFound, "node id continues past a terminal node", tok};
      return std::nullopt;
    }
    int found = -1;
    if (tok == "c" || tok == "f") {
      for (int a = 0; a < n.num_children && found < 0; ++a) {
        const ActionKind k = tree_->action(node, a).kind;
        if (tok == "f" ? k == ActionKind::kFold : (k == ActionKind::kCheck || k == ActionKind::kCall)) found = a;
      }
    } else if (tok[0] == 'b' && tok.size() > 1 &&
               std::all_of(tok.begin() + 1, tok.end(), [](char c) { return c >= '0' && c <= '9'; }) &&
               tok.size() <= 16) {
      const int64_t total = std::stoll(tok.substr(1));
      for (int a = 0; a < n.num_children && found < 0; ++a) {
        const uint32_t ch = tree_->children(node)[size_t(a)];
        const ActionKind k = tree_->node(ch).action.kind;
        if ((k == ActionKind::kBet || k == ActionKind::kRaise || k == ActionKind::kAllIn) &&
            tree_->node(ch).commit[n.player] == total)
          found = a;
      }
    }
    if (found < 0) {
      err = {api::Code::kNotFound, "no such action here", tok};
      return std::nullopt;
    }
    push_action(w, found);
  }
  return w;
}

std::string Navigator::display_path(const Walk& w, size_t upto) const {
  if (upto == 0) return "-";
  std::string out;
  for (size_t i = 0; i < upto; ++i) {
    const Step& s = w.steps[i];
    if (i) out.push_back('/');
    out += s.deal ? "D" + card_string(s.display) : to_string(tree_->action(w.nodes[i], s.action));
  }
  return out;
}

std::string Navigator::resolved_path(const Walk& w, size_t upto) const {
  if (upto == 0) return "-";
  std::string out;
  for (size_t i = 0; i < upto; ++i) {
    const Step& s = w.steps[i];
    if (i) out.push_back('/');
    out += s.deal ? "D" + card_string(s.solved) : to_string(tree_->action(w.nodes[i], s.action));
  }
  return out;
}

std::string Navigator::pio_id(const Walk& w, size_t upto) const {
  std::string out = "r:0";
  for (size_t i = 0; i < upto; ++i) {
    const Step& s = w.steps[i];
    out.push_back(':');
    if (s.deal) {
      out += card_string(s.display);
      continue;
    }
    const uint32_t node = w.nodes[i];
    const uint32_t ch = tree_->children(node)[size_t(s.action)];
    switch (tree_->node(ch).action.kind) {
      case ActionKind::kFold: out += "f"; break;
      case ActionKind::kCheck:
      case ActionKind::kCall: out += "c"; break;
      default: out += "b" + std::to_string(tree_->node(ch).commit[tree_->node(node).player]); break;
    }
  }
  return out;
}

api::Action Navigator::make_action(uint32_t node, int a) const {
  const TreeNode& n = tree_->node(node);
  const uint32_t ch = tree_->children(node)[size_t(a)];
  const TreeNode& c = tree_->node(ch);
  const int actor = n.player, opp = 1 - actor;
  const int64_t sc_actor = n.commit[actor] - street_base_[node][actor];
  const int64_t sc_opp = n.commit[opp] - street_base_[node][opp];
  const int64_t pot = tree_->pot(node), to_call = sc_opp - sc_actor;
  api::Action x;
  x.seat = actor;
  x.total_commit = c.commit[actor];
  x.token = to_string(c.action);
  switch (c.action.kind) {
    case ActionKind::kFold:
      x.kind = api::ActionKind::kFold;
      x.street_to = sc_actor;
      x.pio_token = "f";
      x.label = "Fold";
      break;
    case ActionKind::kCheck:
      x.kind = api::ActionKind::kCheck;
      x.street_to = sc_actor;
      x.pio_token = "c";
      x.label = "Check";
      break;
    case ActionKind::kCall:
      x.kind = api::ActionKind::kCall;
      x.street_to = sc_opp;
      x.pio_token = "c";
      x.label = "Call";
      break;
    default: {
      x.kind = c.action.kind == ActionKind::kBet     ? api::ActionKind::kBet
               : c.action.kind == ActionKind::kRaise ? api::ActionKind::kRaise
                                                     : api::ActionKind::kAllIn;
      x.street_to = c.action.amount;
      x.pio_token = "b" + std::to_string(x.total_commit);
      // bet: size / pot before; raise (facing a bet): raise-to / pot after calling (gui.md §2.13).
      if (to_call > 0) x.pot_fraction = double(x.street_to) / double(pot + to_call);
      else x.pot_fraction = double(x.street_to - sc_actor) / double(pot);
      x.label = (x.kind == api::ActionKind::kBet     ? "Bet "
                 : x.kind == api::ActionKind::kRaise ? "Raise to "
                                                     : "All-in ") +
                std::to_string(x.street_to);
      break;
    }
  }
  x.bucket = size_bucket(x.kind, x.pot_fraction);
  return x;
}

api::NodeHeader Navigator::header(const Walk& w, size_t i) const {
  const uint32_t node = w.nodes[i];
  const TreeNode& n = tree_->node(node);
  api::NodeHeader h;
  h.path = display_path(w, i);
  h.pio_id = pio_id(w, i);
  h.kind = api_kind(n.kind);
  h.street = api_street(n.street);
  h.actor = n.kind == NodeKind::kDecision ? int32_t(n.player) : -1;
  for (Card c : w.display_boards[i]) h.board.push_back(c);
  h.pot = tree_->pot(node);
  for (int s = 0; s < 2; ++s) {
    h.stacks.push_back(meta_.seats[s].stack - n.commit[s]);
    h.committed.push_back(int64_t(std::llround(meta_.seats[s].start_committed)) + n.commit[s]);
  }
  if (n.kind == NodeKind::kDecision)
    for (int a = 0; a < n.num_children; ++a) h.actions.push_back(make_action(node, a));
  if (i + 1 < w.size() && n.kind == NodeKind::kDecision) h.taken = w.steps[i].action;
  return h;
}

void Navigator::scatter(const Walk& w, size_t state, int seat, const float* src, float* out) const {
  const auto& perm = w.perms[state];
  const CardMask bm = mask_of(w.display_boards[state]);
  for (int c = 0; c < kNumCombos; ++c) {
    if (overlaps(combo_mask(c), bm)) {
      out[c] = 0.f;
      continue;
    }
    const int idx = hidx_[seat][size_t(solved_combo(c, perm))];
    out[c] = idx >= 0 ? src[idx] : 0.f;
  }
}

std::vector<float> Navigator::strategy1326(const Walk& w, size_t i) const {
  const uint32_t node = w.nodes[i];
  const TreeNode& n = tree_->node(node);
  const int k = n.num_children, actor = n.player, nh = int(hands_[actor].size());
  std::vector<float> raw(size_t(k) * size_t(nh));
  solver_->average_strategy(NodeRef{node, w.boards[i]}, raw.data());
  std::vector<float> out(size_t(k) * kNumCombos, 0.f);
  for (int a = 0; a < k; ++a) scatter(w, i, actor, raw.data() + size_t(a) * nh, out.data() + size_t(a) * kNumCombos);
  return out;
}

void Navigator::reaches(const Walk& w, std::vector<std::array<std::vector<float>, 2>>& out) const {
  out.assign(w.size(), {});
  for (int s = 0; s < 2; ++s) {
    out[0][s].assign(kNumCombos, 0.f);
    scatter(w, 0, s, weights_[s].data(), out[0][s].data());
  }
  for (size_t i = 1; i < w.size(); ++i) {
    out[i] = out[i - 1];
    const Step& st = w.steps[i - 1];
    if (st.deal) {
      const CardMask cm = card_bit(st.display);
      for (int s = 0; s < 2; ++s)
        for (int c = 0; c < kNumCombos; ++c)
          if (overlaps(combo_mask(c), cm)) out[i][s][size_t(c)] = 0.f;
      continue;
    }
    const uint32_t node = w.nodes[i - 1];
    const int actor = tree_->node(node).player;
    if (!solver_) continue;
    const std::vector<float> strat = strategy1326(w, i - 1);
    const float* row = strat.data() + size_t(st.action) * kNumCombos;
    for (int c = 0; c < kNumCombos; ++c) out[i][actor][size_t(c)] *= row[c];
  }
}

Navigator::Resolution Navigator::resolve(const std::string& path) const {
  Resolution r;
  auto w = walk(path, r.status);
  if (!w) return r;
  r.display_path = display_path(*w, w->steps.size());
  r.resolved_path = resolved_path(*w, w->steps.size());
  r.suit_perm = w->perms.back();
  return r;
}

std::vector<api::NodeHeader> Navigator::line_headers(const Walk& w,
                                                    const std::vector<std::array<std::vector<float>, 2>>& reach) const {
  std::vector<api::NodeHeader> out;
  out.reserve(w.size());
  for (size_t i = 0; i < w.size(); ++i) {
    api::NodeHeader h = header(w, i);
    const TreeNode& n = tree_->node(w.nodes[i]);
    if (solver_ && n.kind == NodeKind::kDecision) {
      const std::vector<float> st = strategy1326(w, i);
      const auto& rc = reach[i][n.player];
      double tot = 0;
      std::vector<double> f(n.num_children, 0.0);
      for (int c = 0; c < kNumCombos; ++c) {
        if (rc[size_t(c)] <= 0.f) continue;
        tot += rc[size_t(c)];
        for (int a = 0; a < n.num_children; ++a) f[size_t(a)] += double(rc[size_t(c)]) * st[size_t(a) * kNumCombos + c];
      }
      for (double& x : f) x = tot > 0 ? x / tot : 0;
      h.action_freq = std::move(f);
    }
    out.push_back(std::move(h));
  }
  return out;
}

api::LineResult Navigator::line(const std::string& path) const {
  api::LineResult r;
  auto w = walk(path, r.status);
  if (!w) return r;
  std::vector<std::array<std::vector<float>, 2>> reach;
  if (solver_) reaches(*w, reach);
  r.nodes = line_headers(*w, reach);
  return r;
}

void Navigator::fill_node(const Walk& w, const api::NodeQuery& q, uint32_t iteration,
                          const std::vector<std::array<std::vector<float>, 2>>& reach, api::NodeView& v) const {
  const size_t last = w.size() - 1;
  const uint32_t node = w.nodes[last];
  const TreeNode& n = tree_->node(node);
  v.header = header(w, last);
  for (int s = 0; s < 2; ++s) v.seats.push_back({s, meta_.seats[s].id, meta_.seats[s].role});
  v.resolved_path = resolved_path(w, w.steps.size());
  v.iteration = iteration;
  // UA1 (gui_contracts.md §4.15): both seats play every node; what the node allows (the facade bounds it by the
  // solution's capabilities). Runouts: a turn or river deal on the line or still to come (a river spot has none).
  v.live_seats = {0, 1};
  bool dealt = false;
  for (const Step& st : w.steps) dealt = dealt || st.deal;
  v.flags.runouts = dealt || n.street != Street::kRiver;
  v.flags.locks = v.flags.tree_edit = n.kind == NodeKind::kDecision;
  // kCategories (E6): per combo at the node's board in display suits; needs no solver.
  if (q.fields & api::kCategories) classify_into(v.header.board, v.made_category, v.draw_flags);
  if (!solver_) return;
  if (q.fields & api::kLineFreq) v.header.line_freq = line_freqs(*tree_, w, reach).back();  // E9

  const auto& rc = reach[last];
  v.present.assign(2 * kNumCombos, 0);
  for (int s = 0; s < 2; ++s)
    for (int c = 0; c < kNumCombos; ++c) v.present[size_t(s) * kNumCombos + c] = rc[s][size_t(c)] > 0.f;
  if (q.fields & api::kReach) {
    v.reach.reserve(2 * kNumCombos);
    for (int s = 0; s < 2; ++s) v.reach.insert(v.reach.end(), rc[s].begin(), rc[s].end());
  }
  const bool decision = n.kind == NodeKind::kDecision;
  const int A = decision ? n.num_children : 0, actor = decision ? n.player : -1;
  std::vector<float> strat;
  if (decision) {
    strat = strategy1326(w, last);
    if (q.fields & api::kStrategy) v.strategy = strat;
  }

  // Matchup weights (nodeview.md §5): w[s][c] = reach[s][c] x opponent reach compatible with c.
  std::array<std::vector<double>, 2> wgt;
  const bool want_m = (q.fields & api::kMatchups) != 0;
  std::array<std::vector<float>, 2> match;
  const CardMask bm = mask_of(w.display_boards[last]);
  for (int s = 0; s < 2; ++s) {
    const auto& opp = rc[1 - s];
    double total = 0;
    std::array<double, kNumCards> per_card{};
    for (int d = 0; d < kNumCombos; ++d) {
      if (opp[size_t(d)] <= 0.f) continue;
      const Hole h = combo_hole(d);
      total += opp[size_t(d)];
      per_card[h.c1] += opp[size_t(d)];
      per_card[h.c2] += opp[size_t(d)];
    }
    wgt[s].assign(kNumCombos, 0.0);
    if (want_m) match[s].assign(kNumCombos, 0.f);
    for (int c = 0; c < kNumCombos; ++c) {
      const bool has_reach = rc[s][size_t(c)] > 0.f;
      const bool need_m =
          want_m && !overlaps(combo_mask(c), bm) && hidx_[s][size_t(solved_combo(c, w.perms[last]))] >= 0;
      if (!has_reach && !need_m) continue;
      const Hole h = combo_hole(c);
      const double m = std::max(0.0, total - per_card[h.c1] - per_card[h.c2] + double(opp[size_t(c)]));
      if (has_reach) wgt[s][size_t(c)] = double(rc[s][size_t(c)]) * m;
      if (need_m) match[s][size_t(c)] = float(m);
    }
  }

  // Structural aggregates: weighted combos per seat; at a decision the actor's action combos and the
  // combo / real (matchup-weighted) frequencies.
  for (int s = 0; s < 2; ++s) {
    double combos = 0;
    for (int c = 0; c < kNumCombos; ++c) combos += rc[s][size_t(c)];
    v.seat_combos.push_back(combos);
  }
  if (decision) {
    const double tot = v.seat_combos[size_t(actor)];
    double wtot = 0;
    for (int c = 0; c < kNumCombos; ++c) wtot += wgt[actor][size_t(c)];
    for (int a = 0; a < A; ++a) {
      double cmb = 0, wcmb = 0;
      for (int c = 0; c < kNumCombos; ++c) {
        const double r = rc[actor][size_t(c)];
        if (r <= 0) continue;
        const double st = strat[size_t(a) * kNumCombos + size_t(c)];
        cmb += r * st;
        wcmb += wgt[actor][size_t(c)] * st;
      }
      v.action_combos.push_back(cmb);
      v.action_freq.push_back(tot > 0 ? cmb / tot : 0);
      v.action_freq_real.push_back(wtot > 0 ? wcmb / wtot : 0);
    }
    v.header.action_freq = v.action_freq;
  }

  if (want_m) {
    v.matchups.reserve(2 * kNumCombos);
    for (int s = 0; s < 2; ++s) v.matchups.insert(v.matchups.end(), match[s].begin(), match[s].end());
  }

  // A source that fills the value fields itself (the live engine, E2). Matchups were already computed above
  // from display reach so they agree with v.reach and v.action_freq_real on isomorphic cards; strip kMatchups
  // so ValueSource::fill does not overwrite them with the solved instance's permuted reach.
  if (values_) {
    api::NodeQuery vq = q;
    vq.fields &= ~uint32_t(api::kMatchups);
    if (values_->fill(NodeRef{node, w.boards[last]}, w.perms[last], vq, v)) return;
  }

  // Values from InstanceValues (v0.1 loaded files: the root from root_values()).
  InstanceValues iv;
  bool have = false;
  if (values_) {
    v.values_iteration = values_->values_iteration();
    v.values_estimated = values_->values_estimated();
    v.values_stale = v.values_iteration > 0 && v.values_iteration < iteration;
    have = v.values_iteration > 0 && values_->values(NodeRef{node, w.boards[last]}, iv);
  }
  std::vector<float> ev, eq, aev;
  if (have && !iv.ev[0].empty() && !iv.ev[1].empty()) {
    ev.assign(2 * kNumCombos, 0.f);
    for (int s = 0; s < 2; ++s) scatter(w, last, s, iv.ev[s].data(), ev.data() + size_t(s) * kNumCombos);
  }
  if (have && !iv.equity[0].empty() && !iv.equity[1].empty()) {
    eq.assign(2 * kNumCombos, 0.f);
    for (int s = 0; s < 2; ++s) scatter(w, last, s, iv.equity[s].data(), eq.data() + size_t(s) * kNumCombos);
  }
  if (have && decision && !iv.action_ev.empty()) {
    const int nh = int(hands_[actor].size());
    aev.assign(size_t(A) * kNumCombos, 0.f);
    for (int a = 0; a < A; ++a)
      scatter(w, last, actor, iv.action_ev.data() + size_t(a) * nh, aev.data() + size_t(a) * kNumCombos);
  }
  const double pot = double(v.header.pot);
  const bool want_val = (q.fields & api::kValues) != 0;
  const bool want_eq = (q.fields & api::kEquity) != 0;
  if (!ev.empty() && want_val) v.ev = ev;
  if (!eq.empty() && want_eq) v.equity = eq;
  if (!v.values_stale && !v.ev.empty() && !v.equity.empty()) {
    v.eqr.assign(2 * kNumCombos, 0.f);
    for (size_t i = 0; i < v.eqr.size(); ++i)
      v.eqr[i] = v.equity[i] > 0 && pot > 0 ? float(v.ev[i] / (double(v.equity[i]) * pot)) : 0.f;
  }
  if (!aev.empty() && (q.fields & api::kActionValues)) v.action_ev = aev;

  for (int s = 0; s < 2; ++s) {
    double wsum = 0, evs = 0, eqs = 0;
    for (int c = 0; c < kNumCombos; ++c) {
      const size_t i = size_t(s) * kNumCombos + size_t(c);
      const double wc = wgt[s][size_t(c)];
      wsum += wc;
      if (!ev.empty()) evs += wc * ev[i];
      if (!eq.empty()) eqs += wc * eq[i];
    }
    if (!ev.empty() && want_val) v.seat_ev.push_back(wsum > 0 ? evs / wsum : 0);
    if (!eq.empty() && want_eq) v.seat_equity.push_back(wsum > 0 ? eqs / wsum : 0);
    if (!v.values_stale && !ev.empty() && want_val && !eq.empty() && want_eq)
      v.seat_eqr.push_back(wsum > 0 && eqs > 0 && pot > 0 ? evs / (eqs * pot) : 0);
  }
  if (decision && !aev.empty()) {
    for (int a = 0; a < A; ++a) {
      double wcmb = 0, evsum = 0;
      for (int c = 0; c < kNumCombos; ++c) {
        if (rc[actor][size_t(c)] <= 0) continue;
        const double wa = wgt[actor][size_t(c)] * strat[size_t(a) * kNumCombos + size_t(c)];
        wcmb += wa;
        evsum += wa * aev[size_t(a) * kNumCombos + size_t(c)];
      }
      v.action_ev_avg.push_back(wcmb > 0 ? evsum / wcmb : 0);
    }
  }
}

api::NodeView Navigator::node(const api::NodeQuery& q, uint32_t iteration) const {
  api::NodeView v;
  auto w = walk(q.path, v.status);
  if (!w) return v;
  std::vector<std::array<std::vector<float>, 2>> reach;
  if (solver_) reaches(*w, reach);
  fill_node(*w, q, iteration, reach, v);
  return v;
}

api::NavResult Navigator::navigate(const api::NodeQuery& q, uint32_t iteration) const {
  api::NavResult r;
  auto w = walk(q.path, r.status);
  if (!w) return r;
  std::vector<std::array<std::vector<float>, 2>> reach;
  if (solver_) reaches(*w, reach);
  if (q.with_line) r.line = line_headers(*w, reach);  // one walk, one reach pass (D35)
  if (q.with_line && solver_ && (q.fields & api::kLineFreq)) {  // E9
    const std::vector<double> f = line_freqs(*tree_, *w, reach);
    for (size_t i = 0; i < r.line.size() && i < f.size(); ++i) r.line[i].line_freq = f[i];
  }
  fill_node(*w, q, iteration, reach, r.node);
  r.node.status = r.status;
  return r;
}

api::ChanceView Navigator::chance(const std::string& path) const {
  api::ChanceView v;
  auto w = walk(path, v.status);
  if (!w) return v;
  const size_t last = w->size() - 1;
  const TreeNode& n = tree_->node(w->nodes[last]);
  v.path = display_path(*w, w->steps.size());
  if (n.kind != NodeKind::kChance) {
    v.status = {api::Code::kInvalidArgument, "not a chance node", v.path};
    return v;
  }
  v.street = api::Street(int(n.street) + 2);
  const auto& perm = w->perms[last];
  const auto inv = inverse(perm);
  const auto& db = w->display_boards[last];
  const ChanceOutcomes& co = outcomes(*w, last);
  for (int c = 0; c < kNumCards; ++c) {
    api::CardOutcome o;
    o.card = c;
    if (std::find(db.begin(), db.end(), Card(c)) != db.end()) {
      o.state = api::CardState::kDead;
      v.cards.push_back(o);
      continue;
    }
    const Card sc = permute_suit(Card(c), perm);
    Card rep = kNoCard;
    for (Card x : co.dealt)
      if (x == sc) rep = sc;
    if (rep == kNoCard)
      for (const IsoChild& ic : co.iso)
        if (ic.card == sc) rep = co.dealt[ic.rep];
    if (rep == kNoCard) {
      o.state = api::CardState::kDead;
    } else {
      o.representative = permute_suit(rep, inv);
      o.state = o.representative == c ? api::CardState::kDealt : api::CardState::kIsomorphic;
    }
    v.cards.push_back(o);
  }
  return v;
}

std::string Navigator::canonical_path(const std::string& any, api::Status& out) const {
  auto w = walk(any, out);
  return w ? display_path(*w, w->steps.size()) : std::string();
}

std::string Navigator::to_pio(const std::string& path, api::Status& out) const {
  auto w = walk(path, out);
  return w ? pio_id(*w, w->steps.size()) : std::string();
}

}  // namespace gs::nav
