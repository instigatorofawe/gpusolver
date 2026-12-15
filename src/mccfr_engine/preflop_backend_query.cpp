// The preflop backend's queries: walks, lines, nodes, chance nodes, values and equity (preflop_backend_impl.hpp).
#include "mccfr_engine/preflop_backend_impl.hpp"

namespace gs::mccfr_engine {

namespace preflop_impl {

// ---- Queries
PathResolution PreflopBackend::resolve(const std::string& path) {
  PathResolution r;
  const Walk w = walk(path, r.status);
  if (w.empty()) return r;
  r.display_path = r.resolved_path = path_of(w, w.size() - 1);
  return r;
}

LineResult PreflopBackend::line(const std::string& path) {
  LineResult r;
  const Walk w = walk(path, r.status);
  if (w.empty()) return r;
  LineEval ev(w);
  for (size_t i = 0; i < w.size(); ++i) r.nodes.push_back(header(ev, i, false));
  return r;
}

NodeView PreflopBackend::node(const NodeQuery& q) {
  NodeView v;
  const Walk w = walk(q.path, v.status);
  if (w.empty()) return v;
  LineEval ev(w);
  fill(ev, q, v);
  return v;
}

NavResult PreflopBackend::navigate(const NodeQuery& q) {
  NavResult r;
  const Walk w = walk(q.path, r.status);
  if (w.empty()) return r;
  LineEval ev(w);
  if (q.with_line)
    for (size_t i = 0; i < w.size(); ++i) r.line.push_back(header(ev, i, (q.fields & api::kLineFreq) != 0));
  fill(ev, q, r.node);
  return r;
}

ChanceView PreflopBackend::chance(const std::string& path) {
  ChanceView v;
  const Walk w = walk(path, v.status);
  if (w.empty()) return v;
  const size_t last = w.size() - 1;
  v.path = path_of(w, last);
  if (w.is_post(last)) {
    const spot::MwNode& tn = tnode(w, last);
    if (tn.kind != gs::NodeKind::kChance) {
      v.status = {Code::kInvalidArgument, "not a chance node", v.path};
      return v;
    }
    v.street = api::Street(street_index(tn.street) + 2);  // the street the card starts
    v.cards_per_deal = 1;
    const CardMask bm = board_mask(w, last);
    for (int c = 0; c < 52; ++c)
      v.cards.push_back((bm >> c) & 1 ? api::CardOutcome{c, api::CardState::kDead, -1}
                                      : api::CardOutcome{c, api::CardState::kDealt, c});
    return v;
  }
  const McNode& nd = spot_.view->node(w.pre.back());
  if (nd.kind != McKind::kFlop) {
    v.status = {Code::kInvalidArgument, "not a chance node", v.path};
    return v;
  }
  // UA1 (unified_app.md §3.3): a flop is offered only where the line goes on into postflop.
  api::detail::flop_chance(v, flop_state(w.pre.back()));
  return v;
}

std::string PreflopBackend::canonical_path(const std::string& any_form, Status& out) {
  std::string p = any_form;
  const std::string scheme = "isolver://open?";
  if (p.rfind(scheme, 0) == 0) {
    const size_t k = p.find("path=");
    p = k == std::string::npos ? "-" : p.substr(k + 5, p.find('&', k) - (k + 5));
  }
  if (p.rfind("r:", 0) == 0) {
    out = {Code::kUnsupported, "Pio node ids do not exist for preflop-rooted spots", p};
    return {};
  }
  const Walk w = walk(p, out);
  return w.empty() ? std::string() : path_of(w, w.size() - 1);
}

api::HandRow PreflopBackend::hand_row(const std::string& path, int32_t combo, bool want_values) {
  if (want_values) return SolveBackend::hand_row(path, combo, true);
  api::HandRow out;
  out.path = path;
  out.combo = combo;
  if (combo < 0 || combo >= api::kNumCombos) {
    out.status = {Code::kInvalidArgument, "combo out of range (expected 0..1325)", path};
    return out;
  }
  const Walk w = walk(path, out.status);
  if (w.empty()) return out;
  const size_t last = w.size() - 1;
  out.path = path_of(w, last);
  if (!is_decision(w, last)) {
    out.status = {Code::kInvalidArgument, "not a decision node", out.path};
    return out;
  }
  const int actor = actor_of(w, last);
  const int A = num_actions(w, last);
  out.actor = actor;
  out.values_estimated = true;
  const bool post = w.is_post(last);
  if (!post) {
    out.actions = spot_.view->node(w.pre[last]).actions;
  } else {
    const uint32_t node = w.post[w.pj(last)];
    out.actions.reserve(size_t(A));
    for (int a = 0; a < A; ++a) out.actions.push_back(post_action(w.root, node, a));
  }

  const Hole hole = combo_hole(combo);
  const int cls = hand_class_of(hole);
  const CardMask bm = board_mask(w, last);
  const bool blocked = bm != 0 && ((combo_mask(combo) & bm) != 0);

  std::array<int32_t, 3> slot_bucket{-1, -1, -1};
  auto bucket_of = [&](int slot) -> int32_t {
    if (slot_bucket[size_t(slot)] < 0) {
      slot_bucket[size_t(slot)] = int32_t(bk_->bucket(slot, hole, w.board.data()));
    }
    return slot_bucket[size_t(slot)];
  };
  if (post && !blocked) {
    out.bucket = bucket_of(street_index(tnode(w, last).street));
  }

  const std::vector<double>* prof_ptr = nullptr;
  auto get_profile = [&]() -> const std::vector<double>& {
    if (!prof_ptr) prof_ptr = &profile();
    return *prof_ptr;
  };
  const nlhe::PostflopPolicy* pol = post ? post_policy() : nullptr;

  double stack_buf[mccfr::kMaxActions];
  std::vector<double> heap_buf;
  auto row_ptr = [&](size_t k) -> double* {
    if (k <= size_t(mccfr::kMaxActions)) return stack_buf;
    heap_buf.resize(k);
    return heap_buf.data();
  };

  float r = blocked ? 0.f : spot_.view->spot().weights[size_t(actor)][size_t(combo)];
  if (r > 0.f) {
    for (size_t i = 0; i < last; ++i) {
      if (!is_decision(w, i) || actor_of(w, i) != actor) continue;
      const size_t k = size_t(num_actions(w, i));
      const size_t a = size_t(taken(w, i));
      if (!w.is_post(i)) {
        const rules::Node& rn = spot_.tree->node(w.pre[i]);
        const std::vector<double>& p = get_profile();
        const double* base = p.data() + size_t(K) * size_t(spot_.tree->action_offset(rn.decision));
        r *= float(base[size_t(cls) * k + a]);
      } else {
        const int slot = street_index(tnode(w, i).street);
        const int32_t b = bucket_of(slot);
        double* rw = row_ptr(k);
        pol->row(public_id(w, i), uint32_t(b), rw);
        r *= float(rw[a]);
      }
      if (!(r > 0.f)) {
        r = 0.f;
        break;
      }
    }
  }

  out.reach = r;
  out.present = r > 0.f;
  out.probs.assign(size_t(A), 0.f);
  if (out.present) {
    if (!post) {
      const rules::Node& rn = spot_.tree->node(w.pre[last]);
      const std::vector<double>& p = get_profile();
      const double* base = p.data() + size_t(K) * size_t(spot_.tree->action_offset(rn.decision));
      for (int a = 0; a < A; ++a) out.probs[size_t(a)] = float(base[size_t(cls) * size_t(A) + size_t(a)]);
    } else {
      double* rw = row_ptr(size_t(A));
      pol->row(public_id(w, last), uint32_t(out.bucket), rw);
      for (int a = 0; a < A; ++a) out.probs[size_t(a)] = float(rw[a]);
    }
  }
  return out;
}

PreflopBackend::Walk PreflopBackend::fail(Walk& w) {
  w.pre.clear();
  w.post.clear();
  w.root = -1;
  return std::move(w);
}

PreflopBackend::Walk PreflopBackend::walk(const std::string& path, Status& err) const {
  Walk w;
  err = {};
  std::vector<std::string> steps;
  if (!(path.empty() || path == "-")) {
    size_t pos = 0;
    for (;;) {
      const size_t end = path.find('/', pos);
      steps.push_back(path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
      if (end == std::string::npos) break;
      pos = end + 1;
    }
  }
  size_t d = steps.size();
  for (size_t i = 0; i < steps.size(); ++i) {
    const std::string& st = steps[i];
    const size_t colon = st.find(':');
    const std::string act = colon == std::string::npos ? st : st.substr(colon + 1);
    if (!act.empty() && act[0] == 'D') {
      d = i;
      break;
    }
  }
  std::string prefix = "-";
  if (d > 0) {
    prefix.clear();
    for (size_t i = 0; i < d; ++i) prefix += (i ? "/" : "") + steps[i];
  }
  w.pre = spot_.view->walk(d == steps.size() ? path : prefix, err);
  if (w.pre.empty() || d == steps.size()) return w;
  const McNode& fr = spot_.view->node(w.pre.back());
  if (fr.kind != McKind::kFlop) {
    err = {Code::kNotFound, "not a chance node", steps[d]};
    return fail(w);
  }
  const int r = bp_ ? bp_->root_of_pre(w.pre.back()) : -1;
  if (r >= 0 && !bk_) {
    err = {Code::kUnsupported, missing_abs_.empty() ? "abstraction file not found" : missing_abs_, steps[d]};
    return fail(w);
  }
  if (r < 0) {
    err = {Code::kNotFound, "postflop is not part of this solution", steps[d]};
    return fail(w);
  }
  // The flop: three cards in one D step (any order; the canonical form sorts them, node_paths.md §8).
  if (steps[d].find(':') != std::string::npos) {
    err = {Code::kInvalidArgument, "a deal has no seat", steps[d]};
    return fail(w);
  }
  const auto flop = parse_cards(std::string_view(steps[d]).substr(1));
  if (!flop || flop->empty()) {
    err = {Code::kInvalidArgument, "malformed step", steps[d]};
    return fail(w);
  }
  if (flop->size() != 3) {
    err = {Code::kNotFound, "a flop root deals three cards", steps[d]};
    return fail(w);
  }
  std::vector<Card> f = *flop;
  std::sort(f.begin(), f.end(), std::greater<Card>());
  if (f[0] == f[1] || f[1] == f[2]) {
    err = {Code::kInvalidArgument, "a card is dealt twice", steps[d]};
    return fail(w);
  }
  w.root = r;
  w.board = f;
  w.post.push_back(0);
  w.nboard.push_back(3);
  w.paths.push_back(fr.path + "/D" + card_string(f[0]) + card_string(f[1]) + card_string(f[2]));
  const spot::MultiwayTree& at = bp_->mw_tree_of(r);
  const nlhe::PostflopRoot& root = bp_->root(r);
  for (size_t i = d + 1; i < steps.size(); ++i) {
    std::string st = steps[i];
    if (st.empty()) {
      err = {Code::kInvalidArgument, "empty path step", st};
      return fail(w);
    }
    const uint32_t cur = w.post.back();
    const spot::MwNode& tn = at.node(cur);
    const auto kids = at.children(cur);
    std::string seat;
    if (const size_t colon = st.find(':'); colon != std::string::npos) {
      seat = st.substr(0, colon);
      st = st.substr(colon + 1);
    }
    if (tn.kind == gs::NodeKind::kChance) {
      const auto c = st.size() > 1 && st[0] == 'D' ? parse_cards(std::string_view(st).substr(1)) : std::nullopt;
      if (!seat.empty() || !c || c->size() != 1) {
        err = {c && c->size() > 1 ? Code::kNotFound : Code::kInvalidArgument,
               c && c->size() > 1 ? "the turn and the river deal one card" : "malformed step", steps[i]};
        return fail(w);
      }
      if (std::find(w.board.begin(), w.board.end(), (*c)[0]) != w.board.end()) {
        err = {Code::kNotFound, "the card is already on the board", steps[i]};
        return fail(w);
      }
      w.board.push_back((*c)[0]);
      w.post.push_back(kids[0]);
      w.nboard.push_back(uint8_t(w.board.size()));
      w.paths.push_back(w.paths.back() + "/D" + card_string((*c)[0]));
      continue;
    }
    if (!st.empty() && st[0] == 'D') {
      err = {Code::kNotFound, "not a chance node", steps[i]};
      return fail(w);
    }
    if (tn.kind != gs::NodeKind::kDecision) {
      err = {Code::kNotFound, "no action after a terminal", steps[i]};
      return fail(w);
    }
    const int actor_seat = root.seat[tn.player];
    if (!seat.empty() && seat != spot_.view->spot().ids[size_t(actor_seat)]) {
      err = {Code::kInvalidArgument, "seat prefix does not match the actor", steps[i]};
      return fail(w);
    }
    int32_t next = -1;
    for (size_t a = 0; a < kids.size(); ++a)
      if (to_string(at.node(kids[a]).action) == st) next = int32_t(kids[a]);
    if (next < 0) {
      const bool well_formed = st == "F" || st == "X" || st == "C" ||
                               ((st[0] == 'R' || st[0] == 'A' || st[0] == 'B') && st.size() > 1 &&
                                std::all_of(st.begin() + 1, st.end(), [](char c) { return c >= '0' && c <= '9'; }));
      err = {well_formed ? Code::kNotFound : Code::kInvalidArgument, well_formed ? "no such action" : "malformed step",
             steps[i]};
      return fail(w);
    }
    w.post.push_back(uint32_t(next));
    w.nboard.push_back(w.nboard.back());
    w.paths.push_back(w.paths.back() + "/" + st);
  }
  return w;
}

api::PostflopState PreflopBackend::flop_state(int32_t pre) const {
  const McNode& nd = spot_.view->node(pre);
  if (nd.kind != McKind::kFlop) return api::PostflopState::kNone;
  const bool has_post = bp_ && bp_->root_of_pre(pre) >= 0;
  if (nd.live() > 2 && !has_post) return api::PostflopState::kMultiway;  // MC14: three-way roots may play on
  if (!has_post) return api::PostflopState::kNoPostflop;
  return bk_ ? api::PostflopState::kAvailable : api::PostflopState::kAbstractionMissing;
}

CardMask PreflopBackend::board_mask(const Walk& w, size_t i) const {
  CardMask m = 0;
  if (!w.is_post(i)) return m;
  for (size_t b = 0; b < w.nboard[w.pj(i)]; ++b) m |= card_bit(w.board[b]);
  return m;
}

int PreflopBackend::actor_of(const Walk& w, size_t i) const {
  if (!w.is_post(i)) return spot_.view->node(w.pre[i]).actor;
  const spot::MwNode& tn = tnode(w, i);
  if (tn.kind != gs::NodeKind::kDecision) return -1;
  return bp_->root(w.root).seat[tn.player];
}

int PreflopBackend::taken(const Walk& w, size_t i) const {
  if (i + 1 < w.pre.size()) return spot_.view->node(w.pre[i + 1]).index_in_parent;
  if (!w.is_post(i)) return 0;  // the flop root's only child
  const auto kids = bp_->mw_tree_of(w.root).children(w.post[w.pj(i)]);
  const auto it = std::find(kids.begin(), kids.end(), w.post[w.pj(i) + 1]);
  return int(it - kids.begin());
}

const std::vector<int>& PreflopBackend::class_combos(int cls) {
  static const std::vector<std::vector<int>> t = [] {
    std::vector<std::vector<int>> v(K);
    for (int c = 0; c < kNumCombos; ++c) v[size_t(hand_class_of_combo(c))].push_back(c);
    return v;
  }();
  return t[size_t(cls)];
}

const std::vector<uint16_t>& PreflopBackend::buckets_at(LineEval& ev, size_t i) {
  std::vector<uint16_t>& b = ev.buckets[i];
  if (b.empty()) {
    b.assign(kNumCombos, cardabs::kNoBucket);
    bk_->board_buckets(std::span<const Card>(ev.w.board.data(), ev.w.nboard[ev.w.pj(i)]), b);
  }
  return b;
}

const std::vector<float>& PreflopBackend::strat_at(LineEval& ev, size_t i) {
  std::vector<float>& out = ev.strat[i];
  if (!out.empty()) return out;
  const Walk& w = ev.w;
  const size_t k = size_t(num_actions(w, i));
  out.assign(k * kNumCombos, 0.f);
  if (!w.is_post(i)) {
    const rules::Node& rn = spot_.tree->node(w.pre[i]);
    const std::vector<double>& p = profile();
    const double* base = p.data() + size_t(K) * size_t(spot_.tree->action_offset(rn.decision));
    for (int cls = 0; cls < K; ++cls)
      for (int c : class_combos(cls))
        for (size_t a = 0; a < k; ++a) out[a * kNumCombos + size_t(c)] = float(base[size_t(cls) * k + a]);
    return out;
  }
  const std::vector<uint16_t>& bk = buckets_at(ev, i);
  const uint32_t node = public_id(w, i);
  const nlhe::PostflopPolicy* pol = post_policy();
  std::vector<double> rows;  // per bucket, computed once
  std::vector<uint8_t> done;
  const uint32_t B = bk_->buckets(street_index(tnode(w, i).street));
  rows.assign(size_t(B) * k, 0.0);
  done.assign(B, 0);
  for (int c = 0; c < kNumCombos; ++c) {
    const uint16_t b = bk[size_t(c)];
    if (b == cardabs::kNoBucket) continue;
    if (!done[b]) {
      pol->row(node, b, rows.data() + size_t(b) * k);
      done[b] = 1;
    }
    for (size_t a = 0; a < k; ++a) out[a * kNumCombos + size_t(c)] = float(rows[size_t(b) * k + a]);
  }
  return out;
}

std::vector<float> PreflopBackend::reach(LineEval& ev, size_t upto, int seat) {
  const Walk& w = ev.w;
  const auto& wt = spot_.view->spot().weights[size_t(seat)];
  std::vector<float> r(wt.begin(), wt.end());
  for (size_t i = 0; i < upto; ++i) {
    if (!is_decision(w, i) || actor_of(w, i) != seat) continue;
    const std::vector<float>& st = strat_at(ev, i);
    const size_t a = size_t(taken(w, i));
    for (int c = 0; c < kNumCombos; ++c) r[size_t(c)] *= st[a * kNumCombos + size_t(c)];
  }
  const CardMask bm = board_mask(w, upto);
  if (bm)
    for (int c = 0; c < kNumCombos; ++c)
      if (combo_mask(c) & bm) r[size_t(c)] = 0.f;
  return r;
}

std::vector<double> PreflopBackend::action_freq(LineEval& ev, size_t i, const std::vector<float>& r) {
  const size_t k = size_t(num_actions(ev.w, i));
  std::vector<double> f(k, 0.0);
  double tot = 0;
  const std::vector<float>& st = strat_at(ev, i);
  for (int c = 0; c < kNumCombos; ++c) {
    if (!(r[size_t(c)] > 0)) continue;
    for (size_t a = 0; a < k; ++a) f[a] += double(r[size_t(c)]) * st[a * kNumCombos + size_t(c)];
    tot += r[size_t(c)];
  }
  for (double& x : f) x = tot > 0 ? x / tot : 0;
  return f;
}

api::Action PreflopBackend::post_action(int r, uint32_t node, int a) const {
  const spot::MultiwayTree& at = bp_->mw_tree_of(r);
  const nlhe::PostflopRoot& root = bp_->root(r);
  const auto& base = street_base_[size_t(root.tmpl)];
  const spot::MwNode& n = at.node(node);
  const spot::MwNode& c = at.node(at.children(node)[size_t(a)]);
  const int actor = n.player;
  // Chips: the template's amounts are engine units (blueprint.hpp), x chip_unit (the path token stays the
  // template's, as the projected heads-up spot's).
  auto chips = [this](int64_t engine_units) { return bp_->to_chips(engine_units); };
  const int64_t sc_actor = chips(n.commit[size_t(actor)] - base[node][size_t(actor)]);
  // The largest street commitment of the others (heads-up: the opponent's).
  int64_t sc_opp = 0;
  for (int k = 0; k < root.players; ++k)
    if (k != actor) sc_opp = std::max<int64_t>(sc_opp, chips(n.commit[size_t(k)] - base[node][size_t(k)]));
  const int64_t pot = bp_->pot_chips(r, node), to_call = sc_opp - sc_actor;
  api::Action x;
  x.seat = root.seat[size_t(actor)];
  x.total_commit = root.commit[size_t(actor)] + chips(c.commit[size_t(actor)]);
  x.token = to_string(c.action);  // pio_token stays empty: no Pio ids in a preflop-rooted tree (mccfr.md §7)
  switch (c.action.kind) {
    case gs::ActionKind::kFold:
      x.kind = ActionKind::kFold;
      x.street_to = sc_actor;
      x.label = "Fold";
      break;
    case gs::ActionKind::kCheck:
      x.kind = ActionKind::kCheck;
      x.street_to = sc_actor;
      x.label = "Check";
      break;
    case gs::ActionKind::kCall:
      x.kind = ActionKind::kCall;
      x.street_to = chips(c.commit[size_t(actor)] - base[node][size_t(actor)]);  // a short stack calls all-in for less
      x.label = "Call";
      break;
    default: {
      x.kind = c.action.kind == gs::ActionKind::kBet     ? ActionKind::kBet
               : c.action.kind == gs::ActionKind::kRaise ? ActionKind::kRaise
                                                         : ActionKind::kAllIn;
      x.street_to = chips(c.action.amount);
      if (to_call > 0) x.pot_fraction = double(x.street_to) / double(pot + to_call);
      else x.pot_fraction = pot > 0 ? double(x.street_to - sc_actor) / double(pot) : 0;
      x.label = (x.kind == ActionKind::kBet     ? "Bet "
                 : x.kind == ActionKind::kRaise ? "Raise to "
                                                : "All-in ") +
                std::to_string(x.street_to);
      const double f = x.pot_fraction;
      x.bucket = x.kind == ActionKind::kAllIn ? api::SizeBucket::kAllIn
                 : f < 0.40                    ? api::SizeBucket::kSmall
                 : f <= 0.80                   ? api::SizeBucket::kMedium
                 : f <= 1.25                   ? api::SizeBucket::kLarge
                                               : api::SizeBucket::kOverbet;
      break;
    }
  }
  return x;
}

NodeHeader PreflopBackend::header(LineEval& ev, size_t i, bool line_freq) {
  const Walk& w = ev.w;
  NodeHeader h;
  h.path = path_of(w, i);
  if (!w.is_post(i)) {
    const McNode& nd = spot_.view->node(w.pre[i]);
    h.kind = nd.kind == McKind::kDecision ? api::NodeKind::kDecision
             : nd.kind == McKind::kFold   ? api::NodeKind::kTerminalFold
             : nd.kind == McKind::kFlop   ? api::NodeKind::kChance
                                          : api::NodeKind::kTerminalShowdown;
    h.street = api::Street::kPreflop;
    h.actor = nd.kind == McKind::kDecision ? nd.actor : -1;
    h.pot = nd.pot();
    for (size_t s = 0; s < nd.commit.size(); ++s) {
      h.stacks.push_back(nd.behind[s]);
      h.committed.push_back(nd.commit[s] + nd.dead[s]);
    }
    if (nd.kind == McKind::kDecision) h.actions = nd.actions;
  } else {
    const spot::MwNode& tn = tnode(w, i);
    const nlhe::PostflopRoot& root = bp_->root(w.root);
    const McNode& fr = spot_.view->node(w.pre.back());
    h.kind = tn.kind == gs::NodeKind::kDecision ? api::NodeKind::kDecision
             : tn.kind == gs::NodeKind::kChance ? api::NodeKind::kChance
             : tn.kind == gs::NodeKind::kFold   ? api::NodeKind::kTerminalFold
                                                : api::NodeKind::kTerminalShowdown;
    h.street = api::Street(street_index(tn.street) + 1);
    h.actor = actor_of(w, i);
    for (size_t b = 0; b < w.nboard[w.pj(i)]; ++b) h.board.push_back(w.board[b]);
    // The contested pot: uncalled chips (a bet capped at a stack that then folded) are not in it (review nit).
    h.pot = bp_->pot_chips(w.root, w.post[w.pj(i)], /*contested=*/true);
    for (size_t s = 0; s < fr.commit.size(); ++s) {
      const int k = root.player_of(int(s));
      const int64_t post = k >= 0 ? bp_->to_chips(tn.commit[size_t(k)]) : 0;  // engine units -> chips
      h.stacks.push_back(fr.behind[s] - post);
      h.committed.push_back(fr.commit[s] + fr.dead[s] + post);
    }
    if (tn.kind == gs::NodeKind::kDecision)
      for (int a = 0; a < tn.num_children; ++a) h.actions.push_back(post_action(w.root, w.post[w.pj(i)], a));
  }
  if (is_decision(w, i)) {
    h.action_freq = action_freq(ev, i, reach(ev, i, actor_of(w, i)));
    if (i + 1 < w.size()) h.taken = taken(w, i);
  }
  if (line_freq) {
    double f = 1;
    for (size_t k = 0; k < i; ++k) {
      if (!is_decision(w, k)) continue;
      f *= action_freq(ev, k, reach(ev, k, actor_of(w, k)))[size_t(taken(w, k))];
    }
    h.line_freq = f;
  }
  return h;
}

const equity::HuComboTable* PreflopBackend::value_combo() {
  if (spot_.tree->seats() != 2) return nullptr;
  if (hu_combo_ || kind_ != Kind::kLoaded) return hu_combo_.get();
  if (!value_combo_tried_) {
    value_combo_tried_ = true;
    if (opts_.model == TerminalModel::kTrueGame && opts_.expected_showdown)
      value_combo_ = load_hu_combo("", false, {});
  }
  return value_combo_.get();
}

const nlhe::NodeValues& PreflopBackend::values_at(const Walk& w) {
  const std::string key = path_of(w, w.size() - 1);
  auto it = value_cache_.find(key);
  if (it != value_cache_.end()) return it->second;
  std::vector<int32_t> line;
  for (size_t i = 0; i < w.size(); ++i) line.push_back(int32_t(public_id(w, i)));
  const size_t nb = w.is_post(w.size() - 1) ? w.nboard[w.pj(w.size() - 1)] : 0;
  nlhe::ValueOptions vo;
  vo.max_deals = opts_.value_deals;
  vo.se_target = opts_.value_se_bb * double(spot_.tree->spot().bb);
  vo.max_seconds = opts_.value_seconds;
  vo.combo = value_combo();
  vo.reached_only = true;  // fill() shows present combos only
  nlhe::NodeValues nv = nlhe::node_values(game(), policy(), line, std::span<const Card>(w.board.data(), nb), vo,
                                          (engine_ ? opts_.trainer.seed : 1) + 104729, value_pool());
  return value_cache_.emplace(key, std::move(nv)).first->second;
}

void PreflopBackend::fill(LineEval& le, const NodeQuery& q, NodeView& v) {
  const Walk& w = le.w;
  const size_t last = w.size() - 1;
  const stub::McSpot& sp = spot_.view->spot();
  const int n = sp.n;
  const bool post = w.is_post(last);
  v.header = header(le, last, (q.fields & api::kLineFreq) != 0);
  for (int s = 0; s < n; ++s) v.seats.push_back({s, sp.ids[size_t(s)], sp.positions[size_t(s)]});
  v.resolved_path = path_of(w, last);
  v.iteration = iteration();
  v.values_iteration = values_iteration_;
  v.values_stale = values_iteration_ < v.iteration;
  v.values_estimated = true;  // sampled values (mccfr.md §7), for pushfold_exact too
  // UA1 (gui_contracts.md §4.15): the node's flags and the seats that play on. Postflop: the root's two seats,
  // bucket strategies, runouts through the turn and river deals (the facade bounds every flag by the
  // capabilities). A flop root: every seat still in, and what the root leads to.
  // MC14: a three-way root's seats, less the ones that folded on the way; the heads-up-only parts (matchups,
  // equity, EQR, runout reports, card-removal frequencies) need exactly two (mc14.md §5).
  // A three-way pot stays three-way for them after a postflop fold (the folded hand's cards are dead).
  bool post_hu = false, post3 = false;
  std::array<bool, 3> live3{};  // UA4: which of the pot's three seats are still in (postflop order)
  if (post) {
    const nlhe::PostflopRoot& root = bp_->root(w.root);
    const spot::MwNode& tn = tnode(w, last);
    post_hu = root.players == 2;
    post3 = root.players == 3;
    for (int k = 0; k < root.players; ++k) {
      v.pot_seats.push_back(int32_t(root.seat[size_t(k)]));  // UA4: every seat that saw the flop
      const bool in = post_hu || !((tn.folded >> k) & 1);
      if (k < 3) live3[size_t(k)] = in;
      if (in) v.live_seats.push_back(int32_t(root.seat[size_t(k)]));
    }
    v.flags.abstracted = true;
    v.flags.runouts = post_hu;
    v.flags.pot_players = root.players;  // stays 3 after a postflop fold (mc14.md §5)
  } else if (const McNode& nd = spot_.view->node(w.pre.back()); nd.kind == McKind::kFlop) {
    for (int s = 0; s < n; ++s)
      if (!nd.folded[size_t(s)]) v.live_seats.push_back(s);
    api::detail::set_postflop(v.flags, flop_state(w.pre.back()));
  } else if (nd.kind == McKind::kDecision) {
    // MC18: preflop decisions take class locks (blueprint postflop nodes do not, v1). The facade clears the flag
    // where the solution cannot lock (opened files, pushfold_exact).
    v.flags.locks = true;
  }
  // kCategories: per combo on the node's board (none before the flop: classify_into leaves both empty).
  if (q.fields & api::kCategories) classify_into(v.header.board, v.made_category, v.draw_flags);
  std::vector<float> rch(size_t(n) * kNumCombos);
  v.present.assign(size_t(n) * kNumCombos, 0);
  for (int s = 0; s < n; ++s) {
    const auto r = reach(le, last, s);
    std::copy(r.begin(), r.end(), rch.begin() + std::ptrdiff_t(s) * kNumCombos);
    for (int c = 0; c < kNumCombos; ++c) v.present[size_t(s) * kNumCombos + size_t(c)] = r[size_t(c)] > 0;
  }
  if (q.fields & api::kReach) v.reach = rch;
  // Range-level weights (nodeview.md §5): at a postflop node the two live seats' reach x matchups (UA1: the
  // heads-up definition, so their aggregates describe one joint distribution); elsewhere, and for folded seats,
  // reach alone (mccfr.md §7: no joint matchup weights multiway).
  std::vector<double> wgt(rch.begin(), rch.end());
  if (post_hu) {
    std::vector<float> match(size_t(n) * kNumCombos, 0.f);
    const std::span<const Card> board(w.board.data(), w.nboard[w.pj(last)]);
    for (int k = 0; k < 2; ++k) {
      const int s = v.live_seats[size_t(k)], o = v.live_seats[size_t(1 - k)];
      const size_t so = size_t(s) * kNumCombos;
      board_matchups(board, std::span<const float, kNumCombos>(rch.data() + size_t(o) * kNumCombos, kNumCombos),
                     std::span<float, kNumCombos>(match.data() + so, kNumCombos));
      const auto& start = sp.weights[size_t(s)];
      for (int c = 0; c < kNumCombos; ++c) {
        if (!(start[size_t(c)] > 0)) match[so + size_t(c)] = 0.f;  // outside the seat's starting range
        wgt[so + size_t(c)] = double(rch[so + size_t(c)]) * match[so + size_t(c)];
      }
    }
    if (q.fields & api::kMatchups) v.matchups = std::move(match);
  }
  // UA4 (gui_contracts.md §4.21): in a pot of three the live seats' weights are reach x the joint weight of the
  // other two seats' hands (pot_equity3's matchups: the folded seat's hand is dead but still holds cards), so the
  // aggregates describe the joint deal the sampled values come from; equity (kEquity) is the three-way showdown
  // share, cached per node like the heads-up one. Only where two or more seats still contest the pot (after two
  // folds there is no showdown: none of it, as MC14) and only when the query reads them: kMatchups, kEquity, the
  // values' range averages (seat_ev, action_ev_avg are weighted by them) or a decision's card-removal frequencies
  // (the joint weights alone are cheap; the runouts run only for kEquity).
  const int A = num_actions(w, last);
  const int actor = actor_of(w, last);
  const bool contested3 = post3 && int(live3[0]) + int(live3[1]) + int(live3[2]) >= 2;
  const bool want_pot3 =
      contested3 &&
      ((q.fields & (api::kEquity | api::kMatchups | api::kValues | api::kActionValues)) != 0 || A > 0);
  const PotEquity3* pe3 = nullptr;
  if (want_pot3) {
    pe3 = &pot3_at(w, rch, v.pot_seats, live3, (q.fields & api::kEquity) != 0);
    std::vector<float> match(size_t(n) * kNumCombos, 0.f);
    for (int k = 0; k < 3; ++k) {
      if (!live3[size_t(k)]) continue;
      const size_t so = size_t(v.pot_seats[size_t(k)]) * kNumCombos;
      const auto& m = pe3->matchups[size_t(k)];
      const auto& start = sp.weights[size_t(v.pot_seats[size_t(k)])];
      for (int c = 0; c < kNumCombos; ++c) {
        match[so + size_t(c)] = start[size_t(c)] > 0 ? m[size_t(c)] : 0.f;
        wgt[so + size_t(c)] = double(rch[so + size_t(c)]) * match[so + size_t(c)];
      }
    }
    if (q.fields & api::kMatchups) v.matchups = std::move(match);
  }
  std::vector<float> strat;
  if (A > 0) {
    strat = strat_at(le, last);
    for (int c = 0; c < kNumCombos; ++c)
      if (!v.present[size_t(actor) * kNumCombos + size_t(c)])
        for (int a = 0; a < A; ++a) strat[size_t(a) * kNumCombos + size_t(c)] = 0.f;
    if (q.fields & api::kStrategy) {
      v.strategy = strat;
      if (post) v.bucket = buckets_at(le, last);
    }
  }
  const bool want_values = values_iteration_ > 0 && (q.fields & (api::kValues | api::kActionValues)) != 0;
  std::vector<float> ev(size_t(n) * kNumCombos, 0.f), aev;
  if (want_values) {
    const nlhe::NodeValues& nv = values_at(w);
    const int C = nv.classes;
    const auto col = [&](int c) { return C == K ? hand_class_of_combo(c) : c; };
    // MC19: the standard errors with the values (no estimate at all: infinity, shown as uncertain).
    const auto se = [](double x) { return std::isfinite(x) ? float(x) : std::numeric_limits<float>::infinity(); };
    std::vector<float> ev_se(size_t(n) * kNumCombos, 0.f);
    for (int s = 0; s < n; ++s)
      for (int c = 0; c < kNumCombos; ++c) {
        const size_t i = size_t(s) * kNumCombos + size_t(c);
        if (!v.present[i]) continue;
        const double x = nv.ev[size_t(s * C + col(c))];
        ev[i] = std::isfinite(x) ? float(x) : 0.f;
        ev_se[i] = std::isfinite(x) ? se(nv.ev_se[size_t(s * C + col(c))]) : std::numeric_limits<float>::infinity();
      }
    if (q.fields & api::kValues) {
      v.ev = ev;
      v.ev_se = std::move(ev_se);
    }
    if (A > 0) {
      aev.assign(size_t(A) * kNumCombos, 0.f);
      std::vector<float> aev_se(size_t(A) * kNumCombos, 0.f);
      for (int a = 0; a < A; ++a)
        for (int c = 0; c < kNumCombos; ++c) {
          if (!v.present[size_t(actor) * kNumCombos + size_t(c)]) continue;
          const double x = nv.action_ev[size_t(a * C + col(c))];
          aev[size_t(a) * kNumCombos + size_t(c)] = std::isfinite(x) ? float(x) : 0.f;
          aev_se[size_t(a) * kNumCombos + size_t(c)] =
              std::isfinite(x) ? se(nv.action_se[size_t(a * C + col(c))]) : std::numeric_limits<float>::infinity();
        }
      if (q.fields & api::kActionValues) {
        v.action_ev = aev;
        v.action_ev_se = std::move(aev_se);
      }
    }
  }
  // UA1: the live seats' showdown equity at a postflop node (cached per node and strategy snapshot).
  const bool want_equity = (post_hu || want_pot3) && (q.fields & api::kEquity) != 0;
  if (want_equity && post_hu) {
    const std::array<std::vector<float>, 2>& eq = equity_at(w, rch, v.live_seats);
    v.equity.assign(size_t(n) * kNumCombos, 0.f);
    for (int k = 0; k < 2; ++k)
      std::copy(eq[size_t(k)].begin(), eq[size_t(k)].end(),
                v.equity.begin() + std::ptrdiff_t(v.live_seats[size_t(k)]) * kNumCombos);
  } else if (want_equity) {  // UA4: the pot of three
    v.equity.assign(size_t(n) * kNumCombos, 0.f);
    for (int k = 0; k < 3; ++k)
      if (live3[size_t(k)] && !pe3->equity[size_t(k)].empty())
        std::copy(pe3->equity[size_t(k)].begin(), pe3->equity[size_t(k)].end(),
                  v.equity.begin() + std::ptrdiff_t(v.pot_seats[size_t(k)]) * kNumCombos);
  }
  const double pot = double(v.header.pot);
  const bool fresh_eqr =
      want_equity && want_values && (q.fields & api::kValues) != 0 && !v.values_stale && pot > 0;
  if (fresh_eqr) {  // nodeview.md §5: ev / (equity x pot), 0 where the equity is 0
    v.eqr.assign(size_t(n) * kNumCombos, 0.f);
    for (size_t i = 0; i < v.eqr.size(); ++i)
      v.eqr[i] = v.equity[i] > 0 ? float(double(ev[i]) / (double(v.equity[i]) * pot)) : 0.f;
  }
  for (int s = 0; s < n; ++s) {
    double combos = 0, wsum = 0, evs = 0, eqs = 0;
    for (int c = 0; c < kNumCombos; ++c) {
      const size_t i = size_t(s) * kNumCombos + size_t(c);
      combos += rch[i];
      wsum += wgt[i];
      evs += wgt[i] * ev[i];
      if (want_equity) eqs += wgt[i] * v.equity[i];
    }
    v.seat_combos.push_back(combos);
    if (want_values) v.seat_ev.push_back(wsum > 0 ? evs / wsum : 0);
    if (want_equity) v.seat_equity.push_back(wsum > 0 ? eqs / wsum : 0);
    if (fresh_eqr) v.seat_eqr.push_back(wsum > 0 && eqs > 0 ? evs / (eqs * pot) : 0);
  }
  if (A > 0) {
    const double tot = v.seat_combos[size_t(actor)];
    double wtot = 0;
    for (int c = 0; c < kNumCombos; ++c) wtot += wgt[size_t(actor) * kNumCombos + size_t(c)];
    for (int a = 0; a < A; ++a) {
      double cmb = 0, wcmb = 0, evsum = 0;
      for (int c = 0; c < kNumCombos; ++c) {
        const size_t i = size_t(actor) * kNumCombos + size_t(c);
        const double st = strat[size_t(a) * kNumCombos + size_t(c)];
        cmb += double(rch[i]) * st;
        wcmb += wgt[i] * st;
        if (!aev.empty()) evsum += wgt[i] * st * aev[size_t(a) * kNumCombos + size_t(c)];
      }
      v.action_combos.push_back(cmb);
      v.action_freq.push_back(tot > 0 ? cmb / tot : 0);
      if (post_hu || post3) v.action_freq_real.push_back(wtot > 0 ? wcmb / wtot : 0);  // UA1: card-removal weighted
      if (want_values) v.action_ev_avg.push_back(wcmb > 0 ? evsum / wcmb : 0);
    }
  }
}

const std::array<std::vector<float>, 2>& PreflopBackend::equity_at(const Walk& w, const std::vector<float>& rch,
                                                   const api::I32Vec& live) {
  const std::string key = path_of(w, w.size() - 1);
  if (equity_iteration_ != iteration() || equity_cache_.size() >= 1024) {
    equity_cache_.clear();
    equity_iteration_ = iteration();
  }
  auto it = equity_cache_.find(key);
  if (it != equity_cache_.end()) return it->second;
  std::array<std::vector<float>, 2> eq;
  const std::span<const Card> board(w.board.data(), w.nboard[w.pj(w.size() - 1)]);
  for (int k = 0; k < 2; ++k) {
    eq[size_t(k)].assign(kNumCombos, 0.f);
    const size_t o = size_t(live[size_t(1 - k)]) * kNumCombos;
    showdown_equity(board, std::span<const float, kNumCombos>(rch.data() + o, kNumCombos),
                    std::span<float, kNumCombos>(eq[size_t(k)].data(), kNumCombos));
  }
  return equity_cache_.emplace(key, std::move(eq)).first->second;
}

const PotEquity3& PreflopBackend::pot3_at(const Walk& w, const std::vector<float>& rch, const api::I32Vec& pot,
                          const std::array<bool, 3>& live, bool equity) {
  const std::string key = path_of(w, w.size() - 1);
  if (pot3_iteration_ != iteration() || pot3_cache_.size() >= 256) {
    pot3_cache_.clear();
    pot3_iteration_ = iteration();
  }
  auto it = pot3_cache_.find(key);
  const auto has_equity = [&](const PotEquity3& p) {
    for (int k = 0; k < 3; ++k)
      if (live[size_t(k)] && p.equity[size_t(k)].empty()) return false;
    return true;
  };
  if (it != pot3_cache_.end() && (!equity || has_equity(it->second))) return it->second;
  const std::span<const Card> board(w.board.data(), w.nboard[w.pj(w.size() - 1)]);
  std::array<std::span<const float, kNumCombos>, 3> r = {
      std::span<const float, kNumCombos>(rch.data() + size_t(pot[0]) * kNumCombos, kNumCombos),
      std::span<const float, kNumCombos>(rch.data() + size_t(pot[1]) * kNumCombos, kNumCombos),
      std::span<const float, kNumCombos>(rch.data() + size_t(pot[2]) * kNumCombos, kNumCombos)};
  PotEquity3 pe = pot_equity3(board, r, live, equity ? value_pool() : nullptr, equity);
  if (it != pot3_cache_.end()) {
    it->second = std::move(pe);
    return it->second;
  }
  return pot3_cache_.emplace(key, std::move(pe)).first->second;
}

}  // namespace preflop_impl

}  // namespace gs::mccfr_engine
