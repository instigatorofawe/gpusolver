// HuBackend node locking (E10; gui_contracts.md §4.13, docs/design/v02_e10.md): gs.locks/1 documents ->
// Solver::set_locks.
//
// Document (JSON):
//   {"schema":"gs.locks/1", "isomorphism":"reject" | "apply_to_class",
//    "locks":[{"path":..., "all_runouts":false, "actions":[...], "strategy":[[1326], ...], "combos":[1326]}]}
// - path: a concrete path (canonical, Pio node id or isolver:// link; resolved like every query, through
//   isomorphic cards) naming one decision node instance, or with all_runouts a canonical path whose deal steps
//   may be "D*" (every deal step reads as D*: every instance of the template node).
// - strategy: one row of 1326 values per action (the node's action order, display suits, combos.hpp order);
//   each locked combo's row is normalized. A combo whose row is all zero is not locked (so a row block copied
//   from a node view, with zeros for combos out of range or blocked, needs no mask).
// - combos (optional): 1326 flags; absent = every combo with a nonzero row.
// - actions (optional): must equal the node's action tokens (a guard against a lock written for another tree).
// Later locks override earlier ones on the same instance and combo (Solver::set_locks).
//
// Isomorphism conflicts (use_isomorphism):
//   1. A specific lock whose path deals a card that shares its solved instance with other cards (the instance
//      stands for several runouts, so the lock would hold on all of them), or an all-runouts lock whose strategy
//      is not invariant under the suit swaps of isomorphic deals above its node. "reject" refuses the document;
//      "apply_to_class" applies it (the isomorphism class shares the lock, suit-permuted).
//   2. Any lock (specific or all-runouts) whose rows or locked combo mask are not invariant under a suit swap that
//      the solve treats as a symmetry on the lock instance's board (board_swaps; any street, river included): the
//      reach into isomorphic, shared subtrees would become asymmetric, violating the solver's symmetry premise.
//      Refused under both "reject" and "apply_to_class".
//   Rows count as invariant when normalized frequencies differ by at most kSymmetryTolerance (a solve's own
//   strategy is that close to symmetric, not bitwise).
// Either way the result reports the conflicts and the arena bytes of a rebuild without isomorphism.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gpusolver/combos.hpp"
#include "gpusolver/isomorphism.hpp"
#include "session/hu_backend.hpp"
#include "session/json_lite.hpp"
#include "spot/spot.hpp"

namespace gs::session {

namespace {

// A malformed document: message and JSON pointer.
struct DocError : std::invalid_argument {
  std::string pointer;
  DocError(const std::string& msg, std::string ptr) : std::invalid_argument(msg), pointer(std::move(ptr)) {}
};

struct ParsedLock {
  std::string path;
  bool all_runouts = false;
  std::vector<std::string> actions;      // optional guard
  std::vector<std::vector<float>> rows;  // k x 1326
  std::vector<uint8_t> combos;           // 1326 or empty
  std::optional<api::Status> error;      // set if this lock entry failed parsing
};

struct ParsedDoc {
  bool apply_to_class = false;
  std::vector<ParsedLock> locks;
};

ParsedLock parse_lock_entry(const json::Value& l, const std::string& at) {
  if (!l.is_object()) throw DocError("gs.locks: a lock must be an object", at);
  ParsedLock p;
  const json::Value* path = l.opt("path");
  if (!path || !path->is_string()) throw DocError("gs.locks: path must be a string", at + "/path");
  p.path = path->str;
  if (const json::Value* ar = l.opt("all_runouts")) {
    if (!ar->is_bool()) throw DocError("gs.locks: all_runouts must be a boolean", at + "/all_runouts");
    p.all_runouts = ar->b;
  }
  if (const json::Value* acts = l.opt("actions")) {
    if (!acts->is_array()) throw DocError("gs.locks: actions must be an array of strings", at + "/actions");
    for (const json::Value& a : acts->arr) {
      if (!a.is_string()) throw DocError("gs.locks: actions must be an array of strings", at + "/actions");
      p.actions.push_back(a.str);
    }
  }
  const json::Value* st = l.opt("strategy");
  if (!st || !st->is_array() || st->arr.empty())
    throw DocError("gs.locks: strategy must be an array of action rows", at + "/strategy");
  for (size_t a = 0; a < st->arr.size(); ++a) {
    const json::Value& row = st->arr[a];
    const std::string rp = at + "/strategy/" + std::to_string(a);
    if (!row.is_array() || row.arr.size() != size_t(kNumCombos))
      throw DocError("gs.locks: a strategy row must have 1326 numbers", rp);
    std::vector<float> r(static_cast<size_t>(kNumCombos), 0.f);
    for (int c = 0; c < kNumCombos; ++c) {
      const json::Value& x = row.arr[size_t(c)];
      // Finite as the solver stores them (float): a double above FLT_MAX would become +inf.
      if (!x.is_number() || !std::isfinite(x.num) || x.num < 0 || !std::isfinite(float(x.num)))
        throw DocError("gs.locks: strategy values must be finite (as float) and >= 0",
                       rp + "/" + std::to_string(c));
      r[size_t(c)] = float(x.num);
    }
    p.rows.push_back(std::move(r));
  }
  // Each combo's row sum, in float and action order as Solver::set_locks normalizes it, must stay finite.
  for (int c = 0; c < kNumCombos; ++c) {
    float sum = 0;
    for (size_t a = 0; a < p.rows.size(); ++a) {
      sum = a == 0 ? p.rows[a][size_t(c)] : sum + p.rows[a][size_t(c)];
      if (!std::isfinite(sum))
        throw DocError("gs.locks: a combo's strategy values must sum to a finite float",
                       at + "/strategy/" + std::to_string(a) + "/" + std::to_string(c));
    }
  }
  if (const json::Value* cm = l.opt("combos")) {
    if (!cm->is_array() || cm->arr.size() != size_t(kNumCombos))
      throw DocError("gs.locks: combos must have 1326 flags", at + "/combos");
    p.combos.resize(size_t(kNumCombos));
    for (int c = 0; c < kNumCombos; ++c) {
      const json::Value& x = cm->arr[size_t(c)];
      if (x.is_bool()) p.combos[size_t(c)] = x.b;
      else if (x.is_number() && (x.num == 0 || x.num == 1)) p.combos[size_t(c)] = x.num != 0;
      else throw DocError("gs.locks: combos flags must be 0 / 1 or booleans", at + "/combos/" + std::to_string(c));
    }
  }
  return p;
}

ParsedDoc parse_doc(const std::string& text) {
  json::Value v;
  try {
    v = json::parse(text);
  } catch (const std::invalid_argument& e) {
    throw DocError(std::string("gs.locks: ") + e.what(), "");
  }
  if (!v.is_object()) throw DocError("gs.locks: the document must be a JSON object", "");
  const json::Value* schema = v.opt("schema");
  if (!schema || !schema->is_string() || schema->str != "gs.locks/1")
    throw DocError("gs.locks: schema must be \"gs.locks/1\"", "/schema");
  ParsedDoc d;
  if (const json::Value* iso = v.opt("isomorphism")) {
    if (!iso->is_string() || (iso->str != "reject" && iso->str != "apply_to_class"))
      throw DocError("gs.locks: isomorphism must be \"reject\" or \"apply_to_class\"", "/isomorphism");
    d.apply_to_class = iso->str == "apply_to_class";
  }
  const json::Value* locks = v.opt("locks");
  if (!locks || !locks->is_array()) throw DocError("gs.locks: locks must be an array", "/locks");
  for (size_t i = 0; i < locks->arr.size(); ++i) {
    const std::string at = "/locks/" + std::to_string(i);
    try {
      d.locks.push_back(parse_lock_entry(locks->arr[i], at));
    } catch (const DocError& e) {
      ParsedLock bad;
      bad.error = api::Status{api::Code::kInvalidArgument, e.what(), e.pointer};
      d.locks.push_back(std::move(bad));
    }
  }
  return d;
}

// The normalized document (stored in saves and returned by get_locks): compact, floats round-trip (%.9g).
std::string normalized_json(const ParsedDoc& d) {
  std::string o = "{\"isomorphism\":";
  o += d.apply_to_class ? "\"apply_to_class\"" : "\"reject\"";
  o += ",\"locks\":[";
  char buf[32];
  for (size_t i = 0; i < d.locks.size(); ++i) {
    const ParsedLock& l = d.locks[i];
    if (i) o += ',';
    o += "{";
    if (!l.actions.empty()) {
      o += "\"actions\":[";
      for (size_t a = 0; a < l.actions.size(); ++a) o += (a ? "," : "") + json::quote(l.actions[a]);
      o += "],";
    }
    o += std::string("\"all_runouts\":") + (l.all_runouts ? "true" : "false");
    if (!l.combos.empty()) {
      o += ",\"combos\":[";
      for (int c = 0; c < kNumCombos; ++c) o += (c ? "," : "") + std::string(l.combos[size_t(c)] ? "1" : "0");
      o += "]";
    }
    o += ",\"path\":" + json::quote(l.path) + ",\"strategy\":[";
    for (size_t a = 0; a < l.rows.size(); ++a) {
      o += a ? ",[" : "[";
      for (int c = 0; c < kNumCombos; ++c) {
        std::snprintf(buf, sizeof buf, "%.9g", double(l.rows[a][size_t(c)]));
        if (c) o += ',';
        o += buf;
      }
      o += "]";
    }
    o += "]}";
  }
  return o + "],\"schema\":\"gs.locks/1\"}";
}

std::array<uint8_t, 4> inverse(const std::array<uint8_t, 4>& p) {
  std::array<uint8_t, 4> inv{};
  for (int s = 0; s < 4; ++s) inv[p[s]] = uint8_t(s);
  return inv;
}

CardMask instance_mask(const TreeLayout& L, Street s, int b) {
  const BoardInstance& bi = L.board(s, b);
  CardMask m = 0;
  for (int j = 0; j < bi.num_cards; ++j) m |= card_bit(bi.cards[j]);
  return m;
}

// Suit transpositions (a < z, solved suits) under which the solve treats board b of street s as symmetric: the
// pairs of interchangeable suits there (isomorphism.hpp, conditions 1-3). Before the river they are read off the
// board's own chance outcomes; on the river off the turn board's, without the river card's suit (a symmetry must
// fix every card dealt after the root board). Empty without isomorphism or without a chance node (a river solve).
// Each of these transpositions is used by isomorphic deals of the solve (at the latest at the root board's chance
// node, whose reach every decision node of the tree influences), so a lock on such a board must be invariant under
// all of them, wherever the node lies relative to the isomorphic deals.
std::vector<std::pair<int, int>> board_swaps(const TreeLayout& L, Street s, int b) {
  int fixed_suit = -1;
  if (s == Street::kRiver) {
    const BoardInstance& bi = L.board(s, b);
    fixed_suit = suit_of(bi.cards[bi.num_cards - 1]);
    b = L.parent_board(s, b);
    if (b < 0) return {};
    s = Street::kTurn;
  }
  std::array<int, 4> cls{0, 1, 2, 3};
  for (const IsoChild& c : L.outcomes(s, b).iso) {
    const int x = cls[size_t(suit_of(L.outcomes(s, b).dealt[c.rep]))], y = cls[size_t(suit_of(c.card))];
    if (x == y) continue;
    for (int& k : cls)
      if (k == y) k = x;
  }
  std::vector<std::pair<int, int>> swaps;
  for (int a = 0; a < 4; ++a)
    for (int z = a + 1; z < 4; ++z)
      if (cls[size_t(a)] == cls[size_t(z)] && a != fixed_suit && z != fixed_suit) swaps.push_back({a, z});
  return swaps;
}

// Largest difference allowed between a combo's normalized lock row and its suit-swapped twin's before a lock counts
// as asymmetric. A solve's own strategy is not bitwise symmetric between suit-isomorphic hands: float rounding in
// the traversal grows through regret matching (about 1e-3 after a few hundred iterations, more early on, with or
// without isomorphism), so a lock copied from a node view must still pass. A deliberate asymmetry is larger.
constexpr double kSymmetryTolerance = 0.05;

}  // namespace

api::LockResult HuBackend::set_locks(const std::string& doc_text, bool apply) {
  api::LockResult r;
  if (!solver_ || !nav_) {
    r.status = {api::Code::kInvalidArgument, "no tree built", ""};
    return r;
  }
  const ActionTree& tree = *tree_;
  const TreeLayout& L = solver_->layout();
  const bool iso = eopt_.isomorphism;
  ParsedDoc doc;
  try {
    doc = parse_doc(doc_text);
  } catch (const DocError& e) {
    r.status = {api::Code::kInvalidArgument, e.what(), e.pointer};
    r.errors.push_back({-1, r.status});
    return r;
  }
  r.locks = int32_t(doc.locks.size());

  // Hand index maps (solver order) per seat.
  std::array<HandIndexMap, 2> hidx;
  for (int p = 0; p < 2; ++p) hidx[size_t(p)] = hand_index_map(solver_->hands(p));

  // Suit swaps between isomorphic runouts above each street (all-runouts invariance), computed once.
  std::array<std::set<std::pair<int, int>>, kNumStreets> swaps_above;
  if (iso) {
    std::set<std::pair<int, int>> acc;
    for (int st = street_index(tree.config().initial_street); st < kNumStreets; ++st) {
      swaps_above[size_t(st)] = acc;
      if (st + 1 >= kNumStreets) break;
      const Street s = Street(st);
      for (int b = 0; b < L.num_boards(s); ++b) {
        const ChanceOutcomes& o = L.outcomes(s, b);
        for (const IsoChild& c : o.iso) {
          int a = suit_of(o.dealt[c.rep]), z = suit_of(c.card);
          if (a > z) std::swap(a, z);
          if (a != z) acc.insert({a, z});
        }
      }
    }
  }

  std::vector<Solver::NodeLock> out;
  std::map<std::pair<uint32_t, int>, std::vector<uint8_t>> rows_by_instance;  // locked hands per instance
  bool unresolvable_conflict = false;
  for (size_t li = 0; li < doc.locks.size(); ++li) {
    const ParsedLock& pl = doc.locks[li];
    const std::string at = "/locks/" + std::to_string(li);
    if (pl.error) {
      r.errors.push_back({int32_t(li), *pl.error});
      continue;
    }
    // ---- The template node and its instances (with the display -> solved suit permutation).
    struct Inst {
      int board;
      std::array<uint8_t, 4> perm;
    };
    uint32_t node = 0;
    std::string solved_path = pl.path;
    std::vector<Inst> insts;
    std::optional<nav::Walk> walk;
    bool path_ok = true;
    if (!pl.all_runouts) {
      api::Status err;
      walk = nav_->walk(pl.path, err);
      if (!walk) {
        r.errors.push_back({int32_t(li),
                            {err.code == api::Code::kOk ? api::Code::kInvalidArgument : err.code,
                             "gs.locks: lock " + std::to_string(li) + ": " + err.message, at + "/path"}});
        continue;
      }
      node = walk->nodes.back();
      solved_path = nav_->resolved_path(*walk, walk->size() - 1);
      insts.push_back({walk->boards.back(), walk->perms.back()});
    } else {
      // Template walk: canonical action tokens (an optional "seat:" prefix), every deal step D*.
      size_t b = 0;
      const std::string& p = pl.path;
      if (!p.empty() && p != "-") {
        for (;;) {
          const size_t e = p.find('/', b);
          std::string tok = p.substr(b, e == std::string::npos ? std::string::npos : e - b);
          const TreeNode& n = tree.node(node);
          if (!tok.empty() && tok[0] == 'D' && tok.find(':') == std::string::npos) {
            if (n.kind != NodeKind::kChance) {
              r.errors.push_back(
                  {int32_t(li),
                   {api::Code::kNotFound, "gs.locks: lock " + std::to_string(li) + ": no chance node at " + tok,
                    at + "/path"}});
              path_ok = false;
              break;
            }
            node = tree.children(node)[0];
          } else {
            if (const size_t colon = tok.find(':'); colon != std::string::npos) tok = tok.substr(colon + 1);
            int found = -1;
            if (n.kind == NodeKind::kDecision)
              for (int a = 0; a < n.num_children && found < 0; ++a)
                if (to_string(tree.action(node, a)) == tok) found = a;
            if (found < 0) {
              r.errors.push_back({int32_t(li),
                                  {api::Code::kNotFound, "gs.locks: lock " + std::to_string(li) + ": no action " + tok,
                                   at + "/path"}});
              path_ok = false;
              break;
            }
            node = tree.children(node)[size_t(found)];
          }
          if (e == std::string::npos) break;
          b = e + 1;
        }
      }
      if (!path_ok) continue;
      if (tree.node(node).kind == NodeKind::kDecision)
        for (int bi = 0; bi < L.num_boards(tree.node(node).street); ++bi) insts.push_back({bi, {0, 1, 2, 3}});
    }
    const TreeNode& n = tree.node(node);
    if (n.kind != NodeKind::kDecision) {
      r.errors.push_back({int32_t(li),
                          {api::Code::kInvalidArgument, "gs.locks: lock " + std::to_string(li) + ": not a decision node",
                           at + "/path"}});
      continue;
    }
    const int k = n.num_children, actor = n.player, nh = solver_->num_hands(actor);
    if (int(pl.rows.size()) != k) {
      r.errors.push_back({int32_t(li),
                          {api::Code::kInvalidArgument,
                           "gs.locks: lock " + std::to_string(li) + ": strategy has " + std::to_string(pl.rows.size()) +
                               " rows, the node has " + std::to_string(k) + " actions",
                           at + "/strategy"}});
      continue;
    }
    if (!pl.actions.empty()) {
      bool same = int(pl.actions.size()) == k;
      for (int a = 0; same && a < k; ++a) same = pl.actions[size_t(a)] == to_string(tree.action(node, a));
      if (!same) {
        r.errors.push_back({int32_t(li),
                            {api::Code::kInvalidArgument,
                             "gs.locks: lock " + std::to_string(li) + ": actions differ from the node's",
                             at + "/actions"}});
        continue;
      }
    }
    // Conflicts (specific lock): a dealt card whose solved instance also stands for other cards.
    if (walk && iso) {
      for (size_t s = 0; s < walk->steps.size(); ++s) {
        const nav::Step& stp = walk->steps[s];
        if (!stp.deal) continue;
        const ChanceOutcomes& o = L.outcomes(tree.node(walk->nodes[s]).street, walk->boards[s]);
        const auto it = std::find(o.dealt.begin(), o.dealt.end(), stp.solved);
        if (it == o.dealt.end()) continue;
        const uint8_t rep = uint8_t(it - o.dealt.begin());
        const auto inv = inverse(walk->perms[s]);
        api::LockConflict c;
        for (const IsoChild& ic : o.iso)
          if (ic.rep == rep) c.runouts.push_back(card_string(permute_suit(ic.card, inv)));
        if (stp.solved != stp.display) c.runouts.push_back(card_string(permute_suit(stp.solved, inv)));
        if (c.runouts.empty()) continue;
        std::sort(c.runouts.begin(), c.runouts.end());
        c.runouts.erase(std::unique(c.runouts.begin(), c.runouts.end()), c.runouts.end());
        c.runouts.erase(std::remove(c.runouts.begin(), c.runouts.end(), card_string(stp.display)), c.runouts.end());
        if (c.runouts.empty()) continue;
        c.lock = int32_t(li);
        c.path = pl.path;
        c.solved_path = solved_path;
        c.reason = "card " + card_string(stp.display) + " is solved together with " + std::to_string(c.runouts.size()) +
                   " isomorphic card(s): the lock would hold on them too";
        r.conflicts.push_back(std::move(c));
        break;  // one dealt-card conflict per lock
      }
    }
    auto locked_combo = [&](int c) {
      if (!pl.combos.empty() && !pl.combos[size_t(c)]) return false;
      double sum = 0;
      for (int a = 0; a < k; ++a) sum += pl.rows[size_t(a)][size_t(c)];
      return sum > 0;
    };
    // Invariance under the suit swaps that the solve treats as symmetries on the instance's board: asymmetric rows or
    // combo masks would make the reach into isomorphic (shared) subtrees asymmetric, which "apply_to_class" cannot
    // resolve.
    bool board_conflict = false;
    if (iso) {
      constexpr std::array<uint8_t, 4> kId{0, 1, 2, 3};
      for (const Inst& in : insts) {
        const auto swaps = board_swaps(L, n.street, in.board);
        if (swaps.empty()) continue;
        const auto inv = inverse(in.perm);
        const CardMask bm = instance_mask(L, n.street, in.board);
        for (const auto& [s1, s2] : swaps) {
          const auto sw = suit_swap(s1, s2);
          bool same = true;
          for (int i = 0; i < nh && same; ++i) {
            const Hole h = solver_->hands(actor)[size_t(i)];
            if (overlaps(h.mask(), bm)) continue;
            const Hole h2 = permute_suit(h, sw);
            if (overlaps(h2.mask(), bm) || hidx[size_t(actor)][size_t(combo_index(h2))] < 0) continue;
            const int d1 = combo_index(in.perm == kId ? h : permute_suit(h, inv));
            const int d2 = combo_index(in.perm == kId ? h2 : permute_suit(h2, inv));
            if (d1 == d2) continue;
            const bool lc = locked_combo(d1), ld = locked_combo(d2);
            if (lc != ld) {
              same = false;
              break;
            }
            if (!lc) continue;
            double sc = 0, sd = 0;
            for (int a = 0; a < k; ++a) {
              sc += pl.rows[size_t(a)][size_t(d1)];
              sd += pl.rows[size_t(a)][size_t(d2)];
            }
            for (int a = 0; a < k && same; ++a)
              same = std::fabs(pl.rows[size_t(a)][size_t(d1)] / sc - pl.rows[size_t(a)][size_t(d2)] / sd) <=
                     kSymmetryTolerance;
          }
          if (!same) {
            int ds1 = inv[size_t(s1)], ds2 = inv[size_t(s2)];
            if (ds1 > ds2) std::swap(ds1, ds2);
            api::LockConflict c;
            c.lock = int32_t(li);
            c.path = pl.path;
            c.solved_path = solved_path;
            c.reason = std::string("the strategy differs between suits ") + "cdhs"[ds1] + " and " + "cdhs"[ds2] +
                       ", which this isomorphic solve treats as interchangeable here (rebuild without isomorphism)";
            r.conflicts.push_back(std::move(c));
            board_conflict = true;
            unresolvable_conflict = true;
            break;
          }
        }
        if (board_conflict) break;
      }
    }
    // All-runouts invariance under the swaps of isomorphic runouts above the node.
    if (pl.all_runouts && iso && !board_conflict) {
      const CardMask root = mask_of(spot_.board);
      for (const auto& [s1, s2] : swaps_above[size_t(street_index(n.street))]) {
        const auto sw = suit_swap(s1, s2);
        bool same = true;
        for (int c = 0; c < kNumCombos && same; ++c) {
          if (overlaps(combo_mask(c), root) || hidx[size_t(actor)][size_t(c)] < 0) continue;
          const int d = combo_index(permute_suit(combo_hole(c), sw));
          if (hidx[size_t(actor)][size_t(d)] < 0) continue;
          const bool lc = locked_combo(c), ld = locked_combo(d);
          if (lc != ld) {
            same = false;
            break;
          }
          if (!lc) continue;
          double sc = 0, sd = 0;
          for (int a = 0; a < k; ++a) {
            sc += pl.rows[size_t(a)][size_t(c)];
            sd += pl.rows[size_t(a)][size_t(d)];
          }
          for (int a = 0; a < k && same; ++a)
            same = std::fabs(pl.rows[size_t(a)][size_t(c)] / sc - pl.rows[size_t(a)][size_t(d)] / sd) <=
                   kSymmetryTolerance;
        }
        if (!same) {
          api::LockConflict c;
          c.lock = int32_t(li);
          c.path = pl.path;
          c.solved_path = pl.path;
          c.reason = std::string("the strategy differs between isomorphic runouts (suits ") + "cdhs"[s1] + " and " +
                     "cdhs"[s2] + " are solved together)";
          r.conflicts.push_back(std::move(c));
          break;
        }
      }
    }
    // ---- Solver-order locks per instance.
    for (const Inst& in : insts) {
      Solver::NodeLock lk;
      lk.at = {node, in.board};
      lk.strategy.assign(size_t(k) * size_t(nh), 0.f);
      lk.hands.assign(size_t(nh), 0);
      const auto inv = inverse(in.perm);
      const CardMask bm = instance_mask(L, n.street, in.board);
      auto& rows = rows_by_instance[{node, in.board}];
      if (rows.empty()) rows.assign(size_t(nh), 0);
      bool any = false;
      for (int i = 0; i < nh; ++i) {
        const Hole h = solver_->hands(actor)[size_t(i)];
        if (overlaps(h.mask(), bm)) continue;
        const int d = combo_index(in.perm == std::array<uint8_t, 4>{0, 1, 2, 3} ? h : permute_suit(h, inv));
        if (!locked_combo(d)) continue;
        lk.hands[size_t(i)] = 1;
        rows[size_t(i)] = 1;
        any = true;
        for (int a = 0; a < k; ++a) lk.strategy[size_t(a) * size_t(nh) + size_t(i)] = pl.rows[size_t(a)][size_t(d)];
      }
      if (any) out.push_back(std::move(lk));
    }
  }
  for (const auto& [key, rows] : rows_by_instance) {
    int64_t n = 0;
    for (const uint8_t x : rows) n += x;
    if (n > 0) {
      ++r.instances;
      r.rows += n;
    }
  }
  if (!r.conflicts.empty()) {
    r.rebuild_offer = true;
    std::array<PrivateHands, 2> ph;
    for (int p = 0; p < 2; ++p) {
      ph[size_t(p)].hands = solver_->hands(p);
      ph[size_t(p)].weights = solver_->initial_weights(p);
    }
    r.bytes = spot::arena_bytes(tree, spot_.board, ph, true);
    r.bytes_without_isomorphism = spot::arena_bytes(tree, spot_.board, ph, false);
  } else {
    r.bytes = solver_->arena_bytes();
  }
  if (!r.errors.empty()) {
    r.status = r.errors.front().status;
    return r;
  }
  if (!r.conflicts.empty() && (!doc.apply_to_class || unresolvable_conflict)) {
    const std::string msg =
        unresolvable_conflict
            ? std::to_string(r.conflicts.size()) +
                  " lock(s) differ between suits that the isomorphic solve treats as interchangeable: rebuild without "
                  "isomorphism"
            : std::to_string(r.conflicts.size()) +
                  " lock(s) distinguish isomorphic cards: rebuild without isomorphism, or apply to the class "
                  "(\"isomorphism\":\"apply_to_class\")";
    r.status = {api::Code::kInvalidArgument, msg,
                "/locks/" + std::to_string(r.conflicts.front().lock) + "/path"};
    return r;
  }
  if (!apply) return r;
  // A refused set changes nothing (Solver::set_locks). The document checks above leave the solver nothing to
  // refuse but its own resources: a device that cannot hold the locked rows (std::bad_alloc).
  try {
    solver_->set_locks(out);
  } catch (const std::invalid_argument& e) {
    r.status = {api::Code::kInvalidArgument, e.what(), "/locks"};
    r.errors.push_back({-1, r.status});
    return r;
  } catch (const std::bad_alloc& e) {
    r.status = {api::Code::kOutOfMemory, std::string("set_locks: the locks were not applied: ") + e.what(), ""};
    return r;
  }
  r.applied = true;
  r.rows = int64_t(solver_->locked_rows());
  locks_json_ = out.empty() ? std::string() : normalized_json(doc);
  measured_it_ = UINT32_MAX;  // the next measurement is the locked game's
  have_gain_ = false;
  if (values_ && values_->has_values()) value_pass();  // the locked strategies change the node values
  return r;
}

}  // namespace gs::session
