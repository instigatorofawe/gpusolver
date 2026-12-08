#include "mccfr_bench_nlhe.hpp"

#include <cstdio>

namespace gs::mccfr::bench {

namespace {

// Rule profiles of tests/fixtures/mccfr/tree_counts.json.
const char* profile_rules(const std::string& name) {
  if (name == "pushfold") return R"([{"allow": ["fold", "allin"]}])";
  if (name == "v1")
    return R"([
      {"when": {"facing": "unopened", "position": ["SB"]}, "allow": ["fold", "call", "raise"], "raise": ["3bb"]},
      {"when": {"facing": "unopened"}, "allow": ["fold", "raise"], "raise": ["2.5bb"]},
      {"when": {"facing": "limp", "position": ["BB"]}, "allow": ["check", "raise"], "raise": ["4x"]},
      {"when": {"level": 1, "position": ["SB", "BB"]}, "allow": ["fold", "call", "raise", "allin"], "raise": ["4x"]},
      {"when": {"level": 1}, "allow": ["fold", "call", "raise", "allin"], "raise": ["3x"]},
      {"when": {"level": 2}, "allow": ["fold", "call", "raise", "allin"], "raise": ["2.2x"]},
      {"allow": ["fold", "call", "allin"]}])";
  throw std::invalid_argument("unknown profile " + name + " (v1, pushfold)");
}

std::string spot_json(const NlheBenchOptions& o) {
  const auto pos = api::stub::mc_position_names(o.seats);
  std::string seats;
  for (size_t i = 0; i < pos.size(); ++i)
    seats += std::string(i ? "," : "") + R"({"id": ")" + pos[i] + R"(", "stack": )" +
             std::to_string(int64_t(o.stack_bb) * 100) + "}";
  return std::string(R"({"schema": "gs.spot/2",
    "game": {"variant": "nlhe", "chip_unit": 1, "bb": 100, "sb": 50, "ante": {"mode": "none"}, "rake": {"pct": 0}},
    "seats": [)") + seats + R"(], "start": {"street": "preflop"},
    "tree": {"kind": "rules", "max_postflop_players": 2, "preflop": )" + profile_rules(o.profile) + "}}";
}

uint64_t mix64(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdull;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ull;
  x ^= x >> 33;
  return x;
}

}  // namespace

NlheBenchGame::NlheBenchGame(const NlheBenchOptions& o) : opts_(o), n_(o.seats) {
  if (n_ < 2 || n_ > kMaxSeats) throw std::invalid_argument("seats must be 2..10");
  mc_ = std::make_unique<api::stub::McTree>(api::stub::parse_mc_spot(spot_json(o)));
  if (o.postflop) {
    const size_t sizes[3] = {1286792, 13960050, 123156254};  // canonical [2,3] / [2,4] / [2,5] indices
    uint64_t s = 0x9E3779B97F4A7C15ull;
    for (int st = 0; st < 3; ++st) {
      bucket_tables_[size_t(st)].resize(sizes[st]);
      for (auto& v : bucket_tables_[size_t(st)]) {
        s = mix64(s + 0x9E3779B97F4A7C15ull);
        v = uint16_t(s % o.buckets);
      }
    }
  }
  add_preflop(0);
  tree_.validate(n_);
  summary_.distinct_postflop_templates = int64_t(templates_.size());
}

uint32_t NlheBenchGame::add_preflop(uint32_t mc) {
  const api::stub::McNode& m = mc_->node(int32_t(mc));
  uint32_t exited = 0;
  for (int s = 0; s < n_; ++s)
    if (m.folded[size_t(s)]) exited |= 1u << s;
  const auto push = [&](PublicNode nd) {
    nd.exited = exited;
    const uint32_t id = tree_.add(nd);
    pre_of_.push_back(mc);
    return id;
  };
  const auto terminal = [&](Term t) {
    PublicNode nd;
    nd.kind = NodeKind::kTerminal;
    nd.aux = uint32_t(terms_.size());
    terms_.push_back(t);
    return push(nd);
  };
  using K = api::stub::McKind;
  if (m.kind == K::kDecision) {
    PublicNode nd;
    nd.kind = NodeKind::kDecision;
    nd.actor = uint8_t(m.actor);
    nd.num_children = uint32_t(m.children.size());
    nd.num_classes = kNumHandClasses;
    nd.average = opts_.preflop_pass ? AverageKind::kPass : AverageKind::kSwa;
    nd.aux = kPreflop;
    const uint32_t id = push(nd);
    ++summary_.preflop_decisions;
    summary_.preflop_actions += int64_t(m.children.size());
    for (size_t a = 0; a < m.children.size(); ++a) {
      const uint32_t c = add_preflop(uint32_t(m.children[a]));
      tree_.set_child(id, uint32_t(a), c);
    }
    return id;
  }
  Term t;
  t.pre = mc;
  int live[kMaxSeats], nl = 0;
  for (int s = 0; s < n_; ++s)
    if (!m.folded[size_t(s)]) live[nl++] = s;
  t.oop = uint8_t(live[0]);
  t.ip = uint8_t(nl > 1 ? live[1] : live[0]);
  if (m.kind == K::kFold) {
    t.kind = Term::kFoldPre;
    return terminal(t);
  }
  if (m.kind == K::kShowdown) {
    t.kind = Term::kShowdownPre;
    return terminal(t);
  }
  // Flop root: two live seats.
  ++summary_.flop_roots;
  if (!opts_.postflop) {
    t.kind = Term::kLeaf;
    return terminal(t);
  }
  const int64_t pot = m.pot();
  const int64_t eff = std::min(m.behind[t.oop], m.behind[t.ip]);
  auto& tmpl = templates_[{pot, eff}];
  if (!tmpl) {
    TreeConfig c;
    c.initial_street = Street::kFlop;
    c.starting_pot = int32_t(pot);
    c.effective_stack = int32_t(eff);
    c.set_sizes(Street::kFlop, BetSizeOptions::parse("33%, 75%", "3x"));
    c.set_sizes(Street::kTurn, BetSizeOptions::parse("50%, 100%", "3x"));
    c.set_sizes(Street::kRiver, BetSizeOptions::parse("50%, 100%", "3x"));
    c.max_raises = {opts_.max_raises, opts_.max_raises, opts_.max_raises};
    c.add_allin_threshold = opts_.add_allin_threshold;
    tmpl = std::make_unique<ActionTree>(c);
  }
  PublicNode ch;
  ch.kind = NodeKind::kChance;
  ch.num_children = 1;
  const uint32_t id = push(ch);
  const uint32_t c = add_postflop(*tmpl, 0, mc, t.oop, t.ip);
  tree_.set_child(id, 0, c);
  return id;
}

uint32_t NlheBenchGame::add_postflop(const ActionTree& at, uint32_t i, uint32_t mc_root, uint8_t oop, uint8_t ip) {
  const TreeNode& tn = at.node(i);
  const uint32_t exited = ((n_ == 32 ? ~0u : (1u << n_) - 1)) & ~(1u << oop) & ~(1u << ip);
  PublicNode nd;
  nd.exited = exited;
  if (tn.kind == gs::NodeKind::kFold || tn.kind == gs::NodeKind::kShowdown) {
    Term t;
    t.kind = tn.kind == gs::NodeKind::kFold ? Term::kFoldPost : Term::kShowdownPost;
    t.pre = mc_root;
    t.post = {tn.commit[0], tn.commit[1]};
    t.folder = int8_t(tn.kind == gs::NodeKind::kFold ? tn.player : -1);
    t.oop = oop;
    t.ip = ip;
    nd.kind = NodeKind::kTerminal;
    nd.aux = uint32_t(terms_.size());
    terms_.push_back(t);
    const uint32_t id = tree_.add(nd);
    pre_of_.push_back(mc_root);
    return id;
  }
  if (tn.kind == gs::NodeKind::kChance) {
    nd.kind = NodeKind::kChance;
  } else {
    nd.kind = NodeKind::kDecision;
    nd.actor = tn.player == 0 ? oop : ip;
    nd.num_classes = opts_.buckets;
    nd.average = AverageKind::kSwa;
    nd.aux = 1 + uint32_t(street_index(tn.street));
    ++summary_.postflop_decisions;
    summary_.postflop_actions += tn.num_children;
    ++summary_.postflop_by_street[size_t(street_index(tn.street))];
  }
  nd.num_children = tn.num_children;
  const uint32_t id = tree_.add(nd);
  pre_of_.push_back(mc_root);
  const auto kids = at.children(i);
  for (uint32_t a = 0; a < kids.size(); ++a) {
    const uint32_t c = add_postflop(at, kids[a], mc_root, oop, ip);
    tree_.set_child(id, a, c);
  }
  return id;
}

std::vector<std::string> NlheBenchGame::describe_templates() const {
  std::vector<std::string> out;
  for (const auto& [key, at] : templates_) {
    char buf[160];
    std::snprintf(buf, sizeof buf, "pot %lld stack %lld: decisions flop %d turn %d river %d", (long long)key.first,
                  (long long)key.second, at->count(Street::kFlop, gs::NodeKind::kDecision),
                  at->count(Street::kTurn, gs::NodeKind::kDecision), at->count(Street::kRiver, gs::NodeKind::kDecision));
    out.push_back(buf);
  }
  return out;
}

uint16_t NlheBenchGame::rank_of_seat(Deal& d, int s) const {
  if (!(d.rank_valid >> s & 1)) {
    omp::Hand h = omp::Hand::empty();
    for (uint8_t c : d.board) h += omp::Hand(c);
    h += omp::Hand(d.hole[size_t(s)][0]);
    h += omp::Hand(d.hole[size_t(s)][1]);
    d.rank[size_t(s)] = eval_.evaluate(h);
    d.rank_valid |= 1u << s;
  }
  return d.rank[size_t(s)];
}

uint32_t NlheBenchGame::bucket(Deal& d, int s, int street) const {
  const uint32_t bit = 1u << (3 * s + street);
  if (!(d.bucket_valid & bit)) {
    const auto& h = d.hole[size_t(s)];
    uint64_t key = uint64_t(std::min(h[0], h[1])) << 8 | std::max(h[0], h[1]);
    for (int i = 0; i < 3 + street; ++i) key = key << 6 | d.board[size_t(i)];
    const auto& table = bucket_tables_[size_t(street)];
    d.bucket[size_t(s)][size_t(street)] = table[mix64(key) % table.size()];
    d.bucket_valid |= bit;
  }
  return d.bucket[size_t(s)][size_t(street)];
}

double NlheBenchGame::showdown(const Term& t, int p, Deal& d) const {
  const api::stub::McNode& m = mc_->node(int32_t(t.pre));
  if (t.kind == Term::kShowdownPre) {
    // k-way all-in: main and side pots by commitment layers; antes (dead) go to the first layer.
    int64_t levels[kMaxSeats];
    int nl = 0;
    for (int s = 0; s < n_; ++s)
      if (!m.folded[size_t(s)]) levels[nl++] = m.commit[size_t(s)];
    std::sort(levels, levels + nl);
    nl = int(std::unique(levels, levels + nl) - levels);
    double won = 0;
    int64_t prev = 0;
    for (int l = 0; l < nl; ++l) {
      int64_t layer = 0;
      for (int s = 0; s < n_; ++s)
        layer += std::min<int64_t>(m.commit[size_t(s)], levels[l]) - std::min<int64_t>(m.commit[size_t(s)], prev);
      if (l == 0)
        for (int s = 0; s < n_; ++s) layer += m.dead[size_t(s)];
      uint16_t best = 0;
      int winners = 0;
      bool mine = false;
      for (int s = 0; s < n_; ++s) {
        if (m.folded[size_t(s)] || m.commit[size_t(s)] < levels[l]) continue;
        const uint16_t r = rank_of_seat(d, s);
        if (r > best) {
          best = r;
          winners = 1;
          mine = s == p;
        } else if (r == best) {
          ++winners;
          mine = mine || s == p;
        }
      }
      if (mine) won += double(layer) / winners;
      prev = levels[l];
    }
    return won - double(m.commit[size_t(p)] + m.dead[size_t(p)]);
  }
  // Heads-up showdown at a flop leaf or the river.
  const int role = p == t.oop ? 0 : 1;
  const double invest = double(m.commit[size_t(p)] + m.dead[size_t(p)] + t.post[size_t(role)]);
  const double total = double(m.pot() + t.post[0] + t.post[1]);
  const uint16_t a = rank_of_seat(d, p), b = rank_of_seat(d, role == 0 ? t.ip : t.oop);
  if (a == b) return total / 2 - invest;
  return a > b ? total - invest : -invest;
}

double NlheBenchGame::utility(uint32_t node, int p, Deal& d) const {
  const PublicNode& n = tree_.nodes[node];
  const api::stub::McNode& pm = mc_->node(int32_t(pre_of_[node]));
  const double pre_invest = double(pm.commit[size_t(p)] + pm.dead[size_t(p)]);
  if (n.kind != NodeKind::kTerminal || (n.exited >> p & 1)) return -pre_invest;  // folded preflop
  const Term& t = terms_[n.aux];
  switch (t.kind) {
    case Term::kFoldPre:
      return p == t.oop ? double(pm.pot()) - pre_invest : -pre_invest;
    case Term::kFoldPost: {
      const int role = p == t.oop ? 0 : 1;
      const double invest = pre_invest + t.post[size_t(role)];
      if (role == t.folder) return -invest;
      return double(pm.pot() + t.post[0] + t.post[1]) - invest;
    }
    default:
      return showdown(t, p, d);
  }
}

}  // namespace gs::mccfr::bench
