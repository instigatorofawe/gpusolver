// PreflopTree accessors, C4 paths (node_paths.md §8) and the gs.sol/2 tree/v2 encoding (gsol_format.md §8.2)
// of the compiled preflop tree (MC3).
#include "gpusolver/mccfr/preflop_tree.hpp"

#include <algorithm>

namespace gs::mccfr::rules {

const Edge& PreflopTree::edge_into(int32_t id) const {
  const Node& nd = node(id);
  return edges_[size_t(node(nd.parent).first_edge) + nd.index_in_parent];
}

int64_t PreflopTree::pot(int32_t id) const {
  int64_t p = 0;
  const auto c = commit(id);
  for (int q = 0; q < n_; ++q) p += c[size_t(q)] + dead_[size_t(q)];
  return p;
}

void PreflopTree::append_token(std::string& out, const Edge& e) {
  switch (e.kind) {
    case ActKind::kFold:
      out += 'F';
      break;
    case ActKind::kCheck:
      out += 'X';
      break;
    case ActKind::kCall:
      out += 'C';
      break;
    case ActKind::kRaise:
      out += 'R';
      out += std::to_string(e.to);
      break;
    case ActKind::kAllIn:
      out += 'A';
      out += std::to_string(e.to);
      break;
  }
}

std::string PreflopTree::token(const Edge& e) {
  std::string s;
  append_token(s, e);
  return s;
}

std::string PreflopTree::path(int32_t id) const {
  std::vector<int32_t> chain;
  for (int32_t x = id; x > 0; x = node(x).parent) chain.push_back(x);
  if (chain.empty()) return "-";
  std::string s;
  for (size_t i = chain.size(); i-- > 0;) {
    append_token(s, edge_into(chain[i]));
    if (i) s += '/';
  }
  return s;
}

namespace {
bool well_formed_step(std::string_view step) {
  if (step == "F" || step == "X" || step == "C") return true;
  if (step.size() < 2 || (step[0] != 'R' && step[0] != 'A' && step[0] != 'B')) return false;
  return std::all_of(step.begin() + 1, step.end(), [](char c) { return c >= '0' && c <= '9'; });
}
}  // namespace

PathWalk PreflopTree::walk(std::string_view path) const {
  PathWalk w;
  if (nodes_.empty()) {
    w.error = PathWalk::kNoSuchAction;
    return w;
  }
  w.line.push_back(0);
  if (path.empty() || path == "-") return w;
  size_t pos = 0;
  while (true) {
    size_t end = path.find('/', pos);
    if (end == std::string_view::npos) end = path.size();
    std::string_view step = path.substr(pos, end - pos);
    w.location = std::string(step);
    if (step.empty()) {
      w.error = PathWalk::kMalformed;
      return w;
    }
    const Node& cur = node(w.line.back());
    std::string_view seat;
    if (const size_t colon = step.find(':'); colon != std::string_view::npos) {
      seat = step.substr(0, colon);
      step = step.substr(colon + 1);
    }
    if (!step.empty() && step[0] == 'D') {
      w.error = cur.kind == NodeKind::kFlopRoot   ? PathWalk::kPastFlop
                : cur.kind == NodeKind::kDecision ? PathWalk::kNotChance
                                                  : PathWalk::kPastTerminal;
      return w;
    }
    if (cur.kind != NodeKind::kDecision) {
      w.error = PathWalk::kPastTerminal;
      return w;
    }
    if (!seat.empty() && seat != spot_.ids[size_t(cur.actor)]) {
      w.error = PathWalk::kSeatMismatch;
      return w;
    }
    int32_t next = -1;
    std::string tok;
    for (const Edge& e : edges(w.line.back())) {
      tok.clear();
      append_token(tok, e);
      if (tok == step) next = e.child;
    }
    if (next < 0) {
      w.error = well_formed_step(step) ? PathWalk::kNoSuchAction : PathWalk::kMalformed;
      return w;
    }
    w.line.push_back(next);
    if (end == path.size()) break;
    pos = end + 1;
  }
  w.location.clear();
  return w;
}

// ---- MC21a: edit selectors (node_paths.md §9) ----

bool step_matches(const SelStep& st, const std::string& actor_id, const Edge& e, int rank, int nraise) {
  if (!st.seat.empty() && st.seat != actor_id) return false;
  if (int(st.kind) != int(e.kind)) return false;
  if (st.chips >= 0) return st.chips == e.to;
  if (e.kind == ActKind::kRaise) return nraise == st.count && rank == st.rank;
  return true;
}

namespace {
const char* kind_word(ActKind k) {
  switch (k) {
    case ActKind::kFold: return "fold";
    case ActKind::kCheck: return "check";
    case ActKind::kCall: return "call";
    case ActKind::kRaise: return "sized raise";
    case ActKind::kAllIn: return "all-in";
  }
  return "?";
}
}  // namespace

const char* action_source_name(ActionSource::Kind k) {
  switch (k) {
    case ActionSource::kRule: return "rule";
    case ActionSource::kDefault: return "default";
    case ActionSource::kCap: return "cap";
    case ActionSource::kEditSetMenu: return "set_menu";
    case ActionSource::kEditAddSize: return "add_size";
    case ActionSource::kEditPattern: return "pattern";
  }
  return "?";
}

const char* edit_status_name(EditStatus::Status s) {
  switch (s) {
    case EditStatus::kApplied: return "applied";
    case EditStatus::kNoEffect: return "no_effect";
    case EditStatus::kUnmatched: return "unmatched";
    case EditStatus::kStale: return "stale";
    case EditStatus::kError: return "error";
  }
  return "?";
}

std::string PreflopTree::selector_step(int32_t id, int edge) const {
  const Node& nd = node(id);
  const auto es = edges(id);
  std::string t = spot_.ids[size_t(nd.actor)] + ":";
  const Edge& e = es[size_t(edge)];
  if (e.kind != ActKind::kRaise) return t + "FXCRA"[int(e.kind)];
  int n = 0, rank = 0;
  for (int i = 0; i < int(es.size()); ++i)
    if (es[size_t(i)].kind == ActKind::kRaise) {
      ++n;
      if (i == edge) rank = n;
    }
  t += 'R';
  if (n > 1) t += std::to_string(rank) + "of" + std::to_string(n);
  return t;
}

std::string PreflopTree::selector(int32_t id) const {
  std::vector<int32_t> chain;
  for (int32_t x = id; x > 0; x = node(x).parent) chain.push_back(x);
  if (chain.empty()) return "-";
  std::string s;
  for (size_t i = chain.size(); i-- > 0;) {
    const Node& c = node(chain[i]);
    s += selector_step(c.parent, c.index_in_parent);
    if (i) s += '/';
  }
  return s;
}

SelectorWalk PreflopTree::walk_selector(const std::vector<SelStep>& sel) const {
  SelectorWalk w;
  if (nodes_.empty()) {
    w.message = "no tree";
    return w;
  }
  w.line.push_back(0);
  for (size_t k = 0; k < sel.size(); ++k) {
    const SelStep& st = sel[k];
    const int32_t id = w.line.back();
    const Node& cur = node(id);
    const std::string head = "step " + std::to_string(k + 1) + " `" + st.text() + "`: ";
    w.step = int32_t(k);
    if (cur.kind != NodeKind::kDecision) {
      w.message = head + "the line ends before it, at " +
                  (cur.kind == NodeKind::kFold       ? "a fold terminal"
                   : cur.kind == NodeKind::kShowdown ? "an all-in showdown"
                                                     : "a flop root") +
                  " (" + path(id) + ")";
      return w;
    }
    const auto es = edges(id);
    int nraise = 0;
    for (const Edge& e : es) nraise += e.kind == ActKind::kRaise;
    int32_t next = -1;
    for (int i = 0, rank = 0; i < int(es.size()); ++i) {
      rank += es[size_t(i)].kind == ActKind::kRaise;
      if (step_matches(st, spot_.ids[size_t(cur.actor)], es[size_t(i)],
                       es[size_t(i)].kind == ActKind::kRaise ? rank : 0, nraise))
        next = es[size_t(i)].child;
    }
    if (next < 0) {
      const std::string& actor = spot_.ids[size_t(cur.actor)];
      std::string offers;
      for (const Edge& e : es) offers += (offers.empty() ? "" : ", ") + token(e);
      std::string why;
      if (!st.seat.empty() && st.seat != actor)
        why = actor + " acts here, not " + st.seat;
      else if (st.kind == SelStep::kRaise && st.chips < 0)
        why = actor + " has " + (nraise == 0 ? std::string("no sized raise") :
                                 std::to_string(nraise) + (nraise == 1 ? " sized raise" : " sized raises")) +
              " here; the edit was written for " +
              (st.count == 1 ? std::string("one") : std::to_string(int(st.count)));
      else if (st.chips >= 0)
        why = actor + " has no " + kind_word(ActKind(st.kind)) + " to " + std::to_string(st.chips) + " here";
      else
        why = actor + " has no " + kind_word(ActKind(st.kind)) + " here";
      w.message = head + why + " (" + offers + " at " + path(id) + ")";
      return w;
    }
    w.line.push_back(next);
  }
  w.step = -1;
  w.ok = true;
  return w;
}

std::string PreflopTree::selector_of_path(std::string_view p) const {
  const PathWalk w = walk(p);
  return w.error == PathWalk::kOk ? selector(w.line.back()) : std::string();
}

std::span<const int16_t> PreflopTree::edits_at(int32_t id) const {
  if (node_edit_off_.empty()) return {};
  return {node_edits_.data() + node_edit_off_[size_t(id)], node_edit_off_[size_t(id) + 1] - node_edit_off_[size_t(id)]};
}

std::span<const Edge> PreflopTree::base_actions(int32_t id) const {
  if (base_off_.empty()) return {};
  return {base_edges_.data() + base_off_[size_t(id)], base_off_[size_t(id) + 1] - base_off_[size_t(id)]};
}

std::span<const ActionSource> PreflopTree::sources(int32_t id, int edge) const {
  if (src_off_.empty()) return {};
  const size_t e = size_t(node(id).first_edge) + size_t(edge);
  return {src_.data() + src_off_[e], src_off_[e + 1] - src_off_[e]};
}

namespace {
void put_u8(std::vector<uint8_t>& b, uint32_t v) { b.push_back(uint8_t(v)); }
void put_u32(std::vector<uint8_t>& b, uint32_t v) {
  for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i)));
}
void put_u64(std::vector<uint8_t>& b, uint64_t v) {
  for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i)));
}
}  // namespace

std::vector<uint8_t> tree_v2_bytes(const PreflopTree& t) { return tree_v2_bytes(t, 169); }

std::vector<uint8_t> tree_v2_bytes(const PreflopTree& t, uint32_t classes) {
  const uint64_t kClasses = classes;
  const int n = t.seats();
  const uint32_t record = 32 + 4 * uint32_t(n);
  std::vector<uint8_t> b;
  b.reserve(12 + t.size() * record);
  put_u32(b, uint32_t(t.size()));
  put_u32(b, uint32_t(n));
  put_u32(b, record);
  uint64_t values = 0;  // strategy/preflop: classes x (k - 1) values per decision, node-id order
  for (int32_t id = 0; id < int32_t(t.size()); ++id) {
    const Node& nd = t.node(id);
    put_u32(b, nd.parent < 0 ? 0xFFFFFFFFu : uint32_t(nd.parent));
    const uint8_t kind = nd.kind == NodeKind::kDecision   ? 0
                         : nd.kind == NodeKind::kFold     ? 2
                         : nd.kind == NodeKind::kShowdown ? 3
                                                          : 4;  // 4: a flop-root leaf (preflop_only)
    put_u8(b, kind);
    put_u8(b, 0);  // street: preflop
    put_u8(b, nd.kind == NodeKind::kDecision ? uint32_t(nd.actor)
              : nd.kind == NodeKind::kFold   ? 0xFFu
                                             : uint32_t(nd.live));
    uint32_t in_kind = 0;  // gsol_format.md §4.1 codes: 0 none, 2 fold, 3 check, 4 call, 6 raise, 7 all-in
    int64_t in_amount = 0;
    if (nd.parent >= 0) {
      const Edge& e = t.edge_into(id);
      in_kind = e.kind == ActKind::kFold    ? 2
                : e.kind == ActKind::kCheck ? 3
                : e.kind == ActKind::kCall  ? 4
                : e.kind == ActKind::kRaise ? 6
                                            : 7;
      if (e.kind == ActKind::kRaise || e.kind == ActKind::kAllIn) in_amount = e.to;
    }
    put_u8(b, in_kind);
    put_u8(b, nd.num_edges);
    put_u8(b, nd.index_in_parent);
    put_u8(b, nd.kind == NodeKind::kFlopRoot ? uint32_t(nd.pot_type) << 2 : 0u);  // flags: pot type, bits 2-4
    put_u8(b, 0);
    put_u32(b, uint32_t(int32_t(in_amount)));
    put_u32(b, uint32_t(int32_t(t.pot(id))));
    put_u32(b, 0);
    if (nd.kind == NodeKind::kDecision) {
      put_u64(b, values);
      values += kClasses * uint64_t(nd.num_edges - 1);
    } else {
      put_u64(b, 0);
    }
    for (const int64_t c : t.commit(id)) put_u32(b, uint32_t(int32_t(c)));
  }
  return b;
}

uint64_t fnv1a64(std::span<const uint8_t> bytes) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (const uint8_t x : bytes) {
    h ^= x;
    h *= 0x100000001b3ull;
  }
  return h;
}

}  // namespace gs::mccfr::rules
