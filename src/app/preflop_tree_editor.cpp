#include "app/preflop_tree_editor.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <unordered_map>

#include "app/format.hpp"
#include "app/preflop.hpp"
#include "gpusolver/api/engine.hpp"

namespace gs::app {

using nlohmann::json;
using ojson = nlohmann::ordered_json;
using gs::api::ActionKind;
using gs::api::NodeKind;

namespace {

ojson parse_obj(std::string_view text) {
  ojson j = ojson::parse(text, nullptr, /*allow_exceptions=*/false);
  return j.is_object() ? j : ojson::object();
}

std::string str_member(const ojson& o, const char* k) {
  const auto it = o.find(k);
  return it != o.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::vector<std::string> split(std::string_view s, char sep) {
  std::vector<std::string> out;
  size_t a = 0;
  while (a <= s.size()) {
    const size_t b = s.find(sep, a);
    out.emplace_back(s.substr(a, b == std::string_view::npos ? std::string_view::npos : b - a));
    if (b == std::string_view::npos) break;
    a = b + 1;
  }
  return out;
}

std::vector<std::string> path_tokens(std::string_view path) {
  if (path.empty() || path == "-") return {};
  return split(path, '/');
}

int64_t token_amount(std::string_view t) {
  if (t.size() < 2 || (t[0] != 'R' && t[0] != 'A' && t[0] != 'B')) return 0;
  return std::atoll(std::string(t.substr(1)).c_str());
}

std::string trim(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
  size_t a = 0;
  while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) ++a;
  return s.substr(a);
}

std::string num_text(double v) {
  std::string s = NumberFormat::fixed(v, 2);
  while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
    const bool dot = s.back() == '.';
    s.pop_back();
    if (dot) break;
  }
  return s;
}

// The edit's place in the normal order (mc21.md §6): 0 a pattern, 1 a node menu op, 2 a node raise remove.
struct OrderItem {
  int cls = 1;
  std::string at;
  int rank = 0;
  ojson e;
  size_t from = 0;
};

int action_rank(std::string_view a) {
  if (a.size() < 1 || a[0] != 'R') return 0;
  if (a == "R") return 1;
  return std::atoi(std::string(a.substr(1)).c_str());
}

OrderItem order_item(const ojson& e, size_t i, const std::string& at_override = {}) {
  OrderItem it;
  it.e = e;
  it.from = i;
  it.at = at_override.empty() ? str_member(e, "at") : at_override;
  const std::string op = str_member(e, "op"), action = str_member(e, "action");
  if (e.contains("when"))
    it.cls = 0;
  else if (op == "remove_action" && !action.empty() && action[0] == 'R')
    it.cls = 2;
  it.rank = it.cls == 2 ? action_rank(action) : 0;
  return it;
}

void sort_items(std::vector<OrderItem>& items) {
  std::stable_sort(items.begin(), items.end(), [](const OrderItem& a, const OrderItem& b) {
    if ((a.cls == 0) != (b.cls == 0)) return a.cls == 0;
    if (a.cls == 0) return false;
    if (a.at != b.at) return a.at < b.at;
    if (a.cls != b.cls) return a.cls < b.cls;
    return a.cls == 2 && a.rank < b.rank;
  });
  // A repeated raise remove at one node goes (the engine's normal form keeps one).
  std::vector<OrderItem> out;
  for (auto& it : items) {
    if (!out.empty() && it.cls == 2 && out.back().cls == 2 && out.back().at == it.at &&
        str_member(out.back().e, "action") == str_member(it.e, "action"))
      continue;
    out.push_back(std::move(it));
  }
  items = std::move(out);
}

const char* kind_word(char k) {
  switch (k) {
    case 'F': return "Fold";
    case 'X': return "Check";
    case 'C': return "Call";
    case 'A': return "All-in";
    default: return "Raise";
  }
}

const char* allow_token(char k) {
  switch (k) {
    case 'F': return "fold";
    case 'X': return "check";
    case 'C': return "call";
    case 'A': return "allin";
    default: return "raise";
  }
}

char kind_of(const gs::api::Action& a) {
  switch (a.kind) {
    case ActionKind::kFold: return 'F';
    case ActionKind::kCheck: return 'X';
    case ActionKind::kCall: return 'C';
    case ActionKind::kAllIn: return 'A';
    default: return 'R';
  }
}

int kind_order(char k) {
  switch (k) {
    case 'F': return 0;
    case 'X': return 1;
    case 'C': return 2;
    case 'R': return 3;
    default: return 4;
  }
}

std::string plural(int64_t n, const char* one, const char* many) {
  return NumberFormat::thousands(n) + " " + (n == 1 ? one : many);
}

std::string signed_count(int64_t d, const char* one, const char* many) {
  const std::string mag = plural(d < 0 ? -d : d, one, many);
  return (d > 0 ? "+" : d < 0 ? "−" : "") + mag;
}

const char* pot_type_words(const std::string& t) {
  if (t == "limped") return "limped pot";
  if (t == "srp") return "single-raised pot";
  if (t == "3bp") return "3-bet pot";
  if (t == "4bp") return "4-bet pot";
  if (t == "5bp+") return "5-bet pot or more";
  return "pot";
}

}  // namespace

// ---- Selectors ------------------------------------------------------------------------------------------------

std::vector<PfStep> parse_pf_selector(std::string_view sel) {
  std::vector<PfStep> out;
  for (const std::string& t : path_tokens(sel)) {
    PfStep s;
    std::string act = t;
    if (const size_t c = t.find(':'); c != std::string::npos) {
      s.seat = t.substr(0, c);
      act = t.substr(c + 1);
    }
    s.kind = act.empty() ? '?' : act[0];
    if (s.kind == 'R' && act.size() > 1) {
      if (const size_t of = act.find("of"); of != std::string::npos) {
        s.rank = std::atoi(act.substr(1, of - 1).c_str());
        s.count = std::atoi(act.substr(of + 2).c_str());
      }
    }
    out.push_back(std::move(s));
  }
  return out;
}

std::string pf_step_action(const PfStep& s) {
  std::string a(1, s.kind);
  if (s.kind == 'R' && s.rank > 0) a += std::to_string(s.rank) + "of" + std::to_string(s.count);
  return a;
}

std::string pf_selector_text(const std::vector<PfStep>& steps) {
  if (steps.empty()) return "-";
  std::string out;
  for (const PfStep& s : steps)
    out += (out.empty() ? "" : "/") + (s.seat.empty() ? "" : s.seat + ":") + pf_step_action(s);
  return out;
}

// ---- tree.edits in a spot --------------------------------------------------------------------------------------

std::optional<std::string> with_tree_edits(std::string_view text, const std::vector<std::string>& edits,
                                           std::optional<bool> open_limps) {
  ojson doc = ojson::parse(text, nullptr, /*allow_exceptions=*/false);
  if (!doc.is_object()) return std::nullopt;
  ojson* spot = &doc;
  if (const auto sp = doc.find("spot"); sp != doc.end() && sp->is_object()) spot = &*sp;
  const auto t = spot->find("tree");
  if (t == spot->end() || !t->is_object()) return std::nullopt;
  ojson& tree = *t;
  if (edits.empty()) {
    tree.erase("edits");
  } else {
    ojson arr = ojson::array();
    for (const std::string& e : edits) arr.push_back(ojson::parse(e, nullptr, false));
    tree["edits"] = std::move(arr);
  }
  if (open_limps) {
    if (*open_limps)
      tree["open_limps"] = true;
    else
      tree.erase("open_limps");
  }
  return doc.dump();
}

std::vector<std::string> normal_edit_order(const std::vector<std::string>& edits) {
  std::vector<OrderItem> items;
  for (size_t i = 0; i < edits.size(); ++i) items.push_back(order_item(parse_obj(edits[i]), i));
  sort_items(items);
  std::vector<std::string> out;
  for (const auto& it : items) out.push_back(it.e.dump());
  return out;
}

std::vector<std::string> normalized_edits(const std::vector<std::string>& edits, const gs::api::TreeDescription& d) {
  if (d.normalized_json.empty() || d.edits.size() != edits.size()) return edits;
  const ojson n = ojson::parse(d.normalized_json, nullptr, false);
  if (!n.is_object() || !n.contains("tree") || !n["tree"].is_object()) return edits;
  const ojson norm = n["tree"].contains("edits") ? n["tree"]["edits"] : ojson::array();
  std::vector<OrderItem> items;
  for (size_t i = 0; i < edits.size(); ++i) {
    const ojson e = parse_obj(edits[i]);
    items.push_back(order_item(e, i, e.contains("at") ? d.edits[i].selector : std::string()));
  }
  sort_items(items);
  if (!norm.is_array() || norm.size() != items.size()) {
    std::vector<std::string> out;
    for (auto& it : items) {
      if (it.e.contains("at") && !it.at.empty()) it.e["at"] = it.at;
      out.push_back(it.e.dump());
    }
    return out;
  }
  std::vector<std::string> out;
  for (size_t k = 0; k < items.size(); ++k) {
    ojson e = norm[k];
    for (const char* key : {"note", "hint"})
      if (items[k].e.contains(key)) e[key] = items[k].e[key];
    out.push_back(e.dump());
  }
  return out;
}

std::vector<std::string> with_hints(const std::vector<std::string>& edits, const gs::api::PreflopEditStatusVec& st) {
  std::vector<std::string> out;
  for (size_t i = 0; i < edits.size(); ++i) {
    ojson e = parse_obj(edits[i]);
    if (e.contains("at") && i < st.size() && !st[i].path.empty() && st[i].status != "stale") e["hint"] = st[i].path;
    out.push_back(e.dump());
  }
  return out;
}

TreeEditsSummary summarize_tree_edits(const std::vector<std::string>& edits, const gs::api::TreeDescription& d) {
  TreeEditsSummary s;
  s.total = int(edits.size());
  std::set<std::string> spots;
  for (size_t i = 0; i < edits.size(); ++i) {
    const ojson e = parse_obj(edits[i]);
    const bool stale = i < d.edits.size() && (d.edits[i].status == "stale" || d.edits[i].status == "error");
    if (stale) ++s.stale;
    if (e.contains("when")) {
      ++s.patterns;
    } else {
      ++s.node_edits;
      spots.insert(i < d.edits.size() && !d.edits[i].selector.empty() ? d.edits[i].selector : str_member(e, "at"));
    }
  }
  s.spots = int(spots.size());
  if (s.stale > 0) {
    s.error = true;
    s.text = s.stale == 1 ? "1 edit no longer matches" : std::to_string(s.stale) + " edits no longer match";
  } else if (s.total == 0) {
    s.text = "No edits";
  } else {
    std::string t;
    if (s.spots > 0) t = s.spots == 1 ? "1 spot" : std::to_string(s.spots) + " spots";
    if (s.patterns > 0)
      t += (t.empty() ? "" : ", ") + (s.patterns == 1 ? std::string("1 pattern") : std::to_string(s.patterns) + " patterns");
    s.text = t + " edited";
  }
  return s;
}

// ---- Re-anchoring -----------------------------------------------------------------------------------------------

std::vector<StaleEditInfo> stale_edits(const std::string& spot_json, const std::vector<std::string>& edits,
                                       const gs::api::TreeDescription& d, const std::vector<std::string>& old_paths,
                                       size_t max_queries) {
  std::vector<StaleEditInfo> out;
  std::map<std::string, gs::api::TreeOutline> outlines;  // by node: one compile each
  bool over = false;
  auto outline = [&](const std::string& from) -> const gs::api::TreeOutline* {
    if (const auto it = outlines.find(from); it != outlines.end()) return &it->second;
    if (outlines.size() >= max_queries) {
      over = true;
      return nullptr;
    }
    return &outlines.emplace(from, gs::api::spot_outline(spot_json, from, 0)).first->second;
  };
  const double bb = spot_big_blind(spot_json);
  auto amount_text = [&](int64_t chips) { return num_text(double(chips) / (bb > 0 ? bb : 100.0)) + "bb"; };
  for (size_t i = 0; i < d.edits.size() && i < edits.size(); ++i) {
    const gs::api::PreflopEditStatus& st = d.edits[i];
    if (st.status != "stale") continue;
    if (out.size() >= kMaxStaleCandidates) break;
    StaleEditInfo info;
    info.index = int(i);
    info.message = st.message;
    const ojson e = parse_obj(edits[i]);
    const std::string ref_path = i < old_paths.size() && !old_paths[i].empty() ? old_paths[i] : str_member(e, "hint");
    const std::vector<std::string> ref = path_tokens(ref_path);
    if (st.stale_step >= 0 && e.contains("at")) {
      // The `at` stopped resolving at step k: the node its first k steps reach offers other raises.
      const std::vector<PfStep> steps = parse_pf_selector(str_member(e, "at"));
      const size_t k = size_t(st.stale_step);
      if (k >= steps.size()) {
        out.push_back(std::move(info));
        continue;
      }
      std::vector<PfStep> prefix(steps.begin(), steps.begin() + long(k));
      over = false;
      const gs::api::TreeOutline* op = outline(pf_selector_text(prefix));
      if (!op) {
        info.unresolved = over;
        out.push_back(std::move(info));
        continue;
      }
      const gs::api::TreeOutline& o = *op;
      const PfStep& bad = steps[k];
      if (!o.nodes.empty() && o.nodes[0].kind == NodeKind::kDecision && (bad.kind == 'R' || bad.kind == 'A')) {
        const gs::api::OutlineNode& n = o.nodes[0];
        const std::vector<PfStep> nsel = parse_pf_selector(n.selector == "-" ? "" : n.selector);
        // The actor's seat id: the node's own selector ends one step above; read it from the stale step when its
        // seat is the actor's (a seat count change leaves no candidate: the seats moved).
        std::string seat = bad.seat;
        int sized = 0;
        for (const auto& a : n.actions) sized += a.kind == ActionKind::kRaise ? 1 : 0;
        const int64_t ref_amount = k < ref.size() ? token_amount(ref[k]) : 0;
        int rank = 0;
        for (const auto& a : n.actions) {
          if (a.kind != ActionKind::kRaise && a.kind != ActionKind::kAllIn) continue;
          PfStep ns = bad;
          ns.kind = a.kind == ActionKind::kAllIn ? 'A' : 'R';
          if (ns.kind == 'R') {
            ++rank;
            ns.rank = sized > 1 ? rank : 0;
            ns.count = sized > 1 ? sized : 0;
          } else {
            ns.rank = ns.count = 0;
          }
          std::vector<PfStep> all = steps;
          all[k] = ns;
          ReanchorCandidate c;
          c.at = pf_selector_text(all);
          c.amount = a.street_to;
          c.exact = ref_amount > 0 && a.street_to == ref_amount;
          c.label = (seat.empty() ? "" : seat + ":") + pf_step_action(bad) + " → " + (seat.empty() ? "" : seat + ":") +
                    pf_step_action(ns) + " (" + (ns.kind == 'A' ? "All-in " : "Raise ") + amount_text(a.street_to) +
                    (c.exact ? ", the same amount" : "") + ")";
          info.candidates.push_back(std::move(c));
        }
        (void)nsel;
        // Preselect: the one exact amount, else the nearest to the reference.
        int exact = -1, exact_n = 0, nearest = -1;
        int64_t best = -1;
        for (size_t c = 0; c < info.candidates.size(); ++c) {
          if (info.candidates[c].exact) exact = int(c), ++exact_n;
          if (ref_amount > 0) {
            const int64_t dist = std::llabs(info.candidates[c].amount - ref_amount);
            if (best < 0 || dist < best) best = dist, nearest = int(c);
          }
        }
        info.preselect = exact_n == 1 ? exact : nearest;
        if (info.candidates.size() == 1 && info.preselect < 0) info.preselect = 0;
      }
    } else if (!st.path.empty() && str_member(e, "op") == "remove_action") {
      // The node resolves; its raise remove names a rank it does not have: the node's raises now.
      over = false;
      const gs::api::TreeOutline* op = outline(st.path);
      if (!op) info.unresolved = over;
      if (op && !op->nodes.empty() && op->nodes[0].kind == NodeKind::kDecision) {
        const gs::api::TreeOutline& o = *op;
        const gs::api::OutlineNode& n = o.nodes[0];
        // Ranks count the node's raises before raise removes: the other removes at this node take theirs.
        std::set<int> taken;
        const std::string at = str_member(e, "at");
        for (size_t j = 0; j < edits.size(); ++j) {
          if (j == i) continue;
          const ojson x = parse_obj(edits[j]);
          if (x.contains("when") || str_member(x, "op") != "remove_action") continue;
          if ((j < d.edits.size() ? d.edits[j].path : std::string()) != st.path) continue;
          if (const int r = action_rank(str_member(x, "action")); r > 0) taken.insert(r);
        }
        int sized = 0;
        for (const auto& a : n.actions) sized += a.kind == ActionKind::kRaise ? 1 : 0;
        const int n4 = sized + int(taken.size());
        int next = 1;
        for (const auto& a : n.actions) {
          if (a.kind != ActionKind::kRaise) continue;
          while (taken.count(next)) ++next;
          ReanchorCandidate c;
          c.action = n4 == 1 ? "R" : "R" + std::to_string(next) + "of" + std::to_string(n4);
          c.amount = a.street_to;
          c.label = str_member(e, "action") + " → " + c.action + " (Raise " + amount_text(a.street_to) + ")";
          info.candidates.push_back(std::move(c));
          ++next;
        }
        if (info.candidates.size() == 1) info.preselect = 0;
      }
    }
    out.push_back(std::move(info));
  }
  return out;
}

std::vector<std::string> reanchored(const std::vector<std::string>& edits, size_t index, const ReanchorCandidate& c) {
  std::vector<std::string> out = edits;
  if (index >= out.size()) return out;
  ojson e = parse_obj(out[index]);
  if (!c.at.empty()) e["at"] = c.at;
  if (!c.action.empty()) e["action"] = c.action;
  e.erase("hint");
  out[index] = e.dump();
  return out;
}

// ---- The model ------------------------------------------------------------------------------------------------

struct PreflopTreeEditorModel::Shared {
  std::atomic<bool> alive{true};
  std::atomic<uint64_t> epoch{0};
};

struct PreflopTreeEditorModel::Job {
  uint64_t epoch = 0;
  std::string draft_spot, base_spot;
  std::string path, selector;
  std::string probe_spot;    // the draft with a probe pattern (the scope's match count)
  std::string preview_spot;  // the draft with the Add size preview
  std::vector<std::string> edits;
  bool normalize = false;
};

struct PreflopTreeEditorModel::Result {
  uint64_t epoch = 0;
  gs::api::TreeDescription draft, base;
  int64_t probe = -1;
  bool has_preview = false;
  gs::api::TreeDescription preview;
  std::vector<StaleEditInfo> stale;
  bool normalize = false;
};

PreflopTreeEditorModel::PreflopTreeEditorModel(UiPoster post)
    : post_(std::move(post)), shared_(std::make_shared<Shared>()) {}

PreflopTreeEditorModel::~PreflopTreeEditorModel() {
  shared_->alive = false;
  ++shared_->epoch;
  worker_.reset();  // joins: nothing the worker posts runs after this (alive is false)
}

bool PreflopTreeEditorModel::same_base(const std::string& a, const std::string& b) {
  auto strip = [](const std::string& t) {
    json j = json::parse(t, nullptr, false);
    if (!j.is_object()) return std::string();
    json* s = j.contains("spot") && j["spot"].is_object() ? &j["spot"] : &j;
    if (s->contains("tree") && (*s)["tree"].is_object()) (*s)["tree"].erase("edits");
    return s->dump();
  };
  return strip(a) == strip(b);
}

void PreflopTreeEditorModel::parse_spot_meta() {
  const json j = json::parse(base_spot_, nullptr, false);
  const json* s = j.is_object() && j.contains("spot") && j["spot"].is_object() ? &j["spot"] : &j;
  seat_ids_.clear();
  rule_words_.clear();
  bb_ = spot_big_blind(base_spot_);
  open_limps_base_ = false;
  if (!s->is_object()) return;
  if (s->contains("seats") && (*s)["seats"].is_array()) {
    for (const auto& x : (*s)["seats"])
      seat_ids_.push_back(x.is_object() && x.contains("id") && x["id"].is_string() ? x["id"].get<std::string>()
                                                                                   : std::string());
  }
  seat_pos_ = position_names(int(seat_ids_.size()));
  for (size_t i = 0; i < seat_ids_.size(); ++i)
    if (seat_ids_[i].empty() && i < seat_pos_.size()) seat_ids_[i] = seat_pos_[i];
  if (s->contains("tree") && (*s)["tree"].is_object()) {
    const json& t = (*s)["tree"];
    open_limps_base_ = t.contains("open_limps") && t["open_limps"].is_boolean() && t["open_limps"].get<bool>();
    max_players_ = t.contains("max_postflop_players") && t["max_postflop_players"].is_number_integer()
                       ? t["max_postflop_players"].get<int>()
                       : 2;
    if (t.contains("preflop") && t["preflop"].is_array())
      for (const auto& r : t["preflop"]) {
        std::string w = preflop_rule_text(r.dump());
        if (const size_t c = w.rfind(": "); c != std::string::npos) w.erase(c);
        rule_words_.push_back(w);
      }
  }
  // Open limps turned on in the window: the standard profile's rules depend on the setting, so the draft builds on
  // the rules the setup tab's checkbox would write (patch_preflop_spot keeps tree.edits); a custom rule list only
  // gets the flag.
  limps_spot_.clear();
  limps_rule_words_.clear();
  if (!open_limps_base_)
    if (const auto st = preflop_setup_from_spot(base_spot_); st && st->profile != PreflopProfile::kCustom) {
      PreflopSetup on = *st;
      on.open_limps = true;
      if (const auto p = patch_preflop_spot(base_spot_, on)) {
        limps_spot_ = *p;
        const json lj = json::parse(limps_spot_, nullptr, false);
        const json* ls = lj.is_object() && lj.contains("spot") && lj["spot"].is_object() ? &lj["spot"] : &lj;
        if (ls->is_object() && ls->contains("tree") && (*ls)["tree"].contains("preflop"))
          for (const auto& r : (*ls)["tree"]["preflop"]) {
            std::string w = preflop_rule_text(r.dump());
            if (const size_t c = w.rfind(": "); c != std::string::npos) w.erase(c);
            limps_rule_words_.push_back(w);
          }
      }
    }
}

// The draft's spot for a list of edits: the document's spot (or its open-limps rules when the window turned open
// limps on) with those edits.
std::string PreflopTreeEditorModel::spot_for(const std::vector<std::string>& edits) const {
  std::optional<bool> limps = draft_.open_limps;
  if (limps && *limps == open_limps_base_) limps.reset();
  if (limps && *limps && !limps_spot_.empty())
    return with_tree_edits(limps_spot_, edits, std::nullopt).value_or(limps_spot_);
  return with_tree_edits(base_spot_, edits, limps).value_or(base_spot_);
}

const std::vector<std::string>& PreflopTreeEditorModel::draft_rule_words() const {
  return draft_.open_limps.value_or(false) && !open_limps_base_ && !limps_spot_.empty() ? limps_rule_words_
                                                                                        : rule_words_;
}

bool PreflopTreeEditorModel::can_edit() const { return !read_only_ && !view_pending_ && !checking_ && !question_; }

// A browser path below the flop (a deal step "D…", then postflop actions): the preflop decision that led there
// (the last preflop action's node). Selectors and preflop paths pass through.
std::string PreflopTreeEditorModel::preflop_target(const std::string& at) {
  if (at.empty() || at == "-" || at.find(':') != std::string::npos) return at.empty() ? "-" : at;
  std::vector<std::string> toks = path_tokens(at);
  for (size_t i = 0; i < toks.size(); ++i)
    if (!toks[i].empty() && toks[i][0] == 'D') {
      toks.resize(i > 0 ? i - 1 : 0);
      break;
    }
  std::string target;
  for (const auto& t : toks) target += (target.empty() ? "" : "/") + t;
  return target.empty() ? "-" : target;
}

void PreflopTreeEditorModel::open(const std::string& spot_json, bool read_only, const std::string& at) {
  ++shared_->epoch;
  busy_ = false;
  view_pending_ = false;
  read_only_ = read_only;
  base_spot_ = spot_json;
  parse_spot_meta();
  original_ = Draft{spot_tree_edits(spot_json), std::nullopt};
  draft_ = original_;
  past_.clear();
  future_.clear();
  question_.reset();
  waiting_.clear();
  checking_ = false;
  terms_.clear();
  scope_ = PfEditScope::kThisSpot;
  anchor_ = 0;
  preview_size_.clear();
  preview_text_.clear();
  preview_error_ = false;
  spots_.clear();
  spots_rev_ = ~uint64_t(0);
  error_text_.clear();
  status_text_.clear();
  statuses_.clear();
  stale_.clear();
  rows_.clear();
  edit_rows_.clear();
  path_ = selector_ = preflop_target(at);
  ++revision_draft_;
  submit();
  // First answer: adopt the engine's normal form of a hand-written list (indices then match the file's).
  ++revision_;
}

void PreflopTreeEditorModel::refresh_base(const std::string& spot_json, std::function<void(bool)> on_done) {
  base_spot_ = spot_json;
  parse_spot_meta();
  if (!dirty()) {
    original_ = Draft{spot_tree_edits(spot_json), std::nullopt};
    draft_ = original_;
    past_.clear();
    future_.clear();
    question_.reset();  // its indices were the old list's
  }
  ++revision_draft_;
  submit(std::move(on_done));
}

std::string PreflopTreeEditorModel::draft_spot_json() const {
  return spot_for(draft_.edits);
}

bool PreflopTreeEditorModel::dirty() const { return !(draft_ == original_); }

bool PreflopTreeEditorModel::can_apply() const {
  return !read_only_ && !view_pending_ && dirty() && draft_ok_ && !question_ && error_text_.empty();
}

std::string PreflopTreeEditorModel::applied_spot_json() const {
  return spot_for(with_hints(draft_.edits, statuses_));
}

std::string PreflopTreeEditorModel::applied_summary() const {
  gs::api::TreeDescription d;
  d.edits = statuses_;
  return summarize_tree_edits(draft_.edits, d).text;
}

// ---- Queries ----------------------------------------------------------------------------------------------------

void PreflopTreeEditorModel::submit(std::function<void(bool)> on_done, bool preview_only) {
  Job j;
  j.epoch = ++shared_->epoch;
  j.draft_spot = draft_spot_json();
  j.base_spot = base_spot_;
  j.path = path_;
  j.selector = selector_;
  j.edits = draft_.edits;
  j.normalize = past_.empty() && !dirty();
  if (scope_ != PfEditScope::kThisSpot && at_decision() && !read_only_) {
    const std::string w = when_json();
    if (!w.empty()) {
      ojson probe = {{"op", "remove_action"}, {"when", ojson::parse(w)}, {"action", "A"}};
      const std::string at = at_for_scope();
      if (!at.empty()) probe["at"] = at;
      std::vector<std::string> e = draft_.edits;
      e.push_back(probe.dump());
      j.probe_spot = spot_for(e);
    }
  }
  const std::string size = trim(preview_size_);
  if (!size.empty() && check_size(size).empty() && at_decision() && !read_only_) {
    ojson add = {{"op", "add_size"}, {"size", size}};
    const std::string at = at_for_scope();
    const std::string w = scope_ == PfEditScope::kThisSpot ? std::string() : when_json();
    if (!w.empty()) add["when"] = ojson::parse(w);
    if (!at.empty()) add["at"] = at;
    std::vector<std::string> e = draft_.edits;
    e.push_back(add.dump());
    j.preview_spot = spot_for(e);
  }
  busy_ = true;
  if (!preview_only) view_pending_ = true;  // a preview leaves the view (and the ops on it) as they are
  ++revision_;
  if (on_changed) on_changed();
  std::shared_ptr<Shared> sh = shared_;
  UiPoster post = post_;
  if (on_done) waiting_.push_back(std::move(on_done));  // answered by the next settled result, whichever job
  worker_->submit([this, sh, post, j = std::move(j)]() mutable {
    if (!sh->alive || sh->epoch != j.epoch) return;
    Result r;
    r.epoch = j.epoch;
    r.normalize = j.normalize;
    r.draft = gs::api::describe_tree(j.draft_spot, j.path, 1);
    if (r.draft.outline.nodes.empty() && r.draft.total_nodes > 0 && j.selector != j.path)
      r.draft = gs::api::describe_tree(j.draft_spot, j.selector, 1);
    if (r.draft.outline.nodes.empty() && r.draft.total_nodes > 0 && j.path != "-")
      r.draft = gs::api::describe_tree(j.draft_spot, "-", 1);
    if (!sh->alive || sh->epoch != j.epoch) return;
    // The same node in the document's tree: by selector (it follows size changes), else by C4 path.
    std::string sel = j.selector, path = j.path;
    if (!r.draft.outline.nodes.empty()) {
      sel = r.draft.outline.nodes[0].selector;
      path = r.draft.outline.nodes[0].path;
    }
    r.base = gs::api::describe_tree(j.base_spot, sel.empty() ? path : sel, 1);
    if (r.base.outline.nodes.empty() && r.base.total_nodes > 0 && !sel.empty() && sel != path)
      r.base = gs::api::describe_tree(j.base_spot, path, 1);
    if (!sh->alive || sh->epoch != j.epoch) return;
    if (!j.probe_spot.empty()) {
      const gs::api::TreeDescription p = gs::api::describe_tree(j.probe_spot, "-", 0);
      if (p.total_nodes > 0 && p.edits.size() == j.edits.size() + 1) r.probe = p.edits.back().decisions;
    }
    if (!j.preview_spot.empty()) {
      r.has_preview = true;
      r.preview = gs::api::describe_tree(j.preview_spot, path, 0);
    }
    bool any_stale = false;
    for (const auto& s : r.draft.edits) any_stale = any_stale || s.status == "stale";
    if (any_stale && sh->alive && sh->epoch == j.epoch) r.stale = stale_edits(j.draft_spot, j.edits, r.draft);
    if (!sh->alive || sh->epoch != j.epoch) return;
    post([this, sh, r = std::move(r)]() mutable {
      if (!sh->alive || sh->epoch != r.epoch) return;
      const bool ok = r.draft.total_nodes > 0;
      if (!apply_result(std::move(r))) return;  // resubmitted (normal form): the next result answers
      std::vector<std::function<void(bool)>> w = std::move(waiting_);
      waiting_.clear();
      for (auto& f : w)
        if (f) f(ok);
    });
  });
}

bool PreflopTreeEditorModel::apply_result(Result r) {
  busy_ = false;
  view_pending_ = false;
  // Open: a list that is not in the normal form takes it (indices then are the file's after the next Apply).
  if (r.normalize && r.draft.status.ok() && !r.draft.normalized_json.empty()) {
    const std::vector<std::string> n = normalized_edits(draft_.edits, r.draft);
    if (n != draft_.edits) {
      draft_.edits = n;
      original_.edits = n;
      submit();
      return false;
    }
  }
  const gs::api::TreeDescription& d = r.draft;
  if (d.total_nodes == 0) {
    // The draft does not build at all: the message, the view stays where it was.
    draft_ok_ = false;
    error_text_ = d.status.message.empty() ? "The tree cannot be built" : d.status.message;
    if (!d.status.location.empty()) error_text_ = "At " + d.status.location + ": " + error_text_;
    ++revision_;
    if (on_changed) on_changed();
    return true;
  }
  draft_ok_ = d.status.ok();
  error_text_.clear();
  if (!d.status.ok()) {
    error_text_ = d.status.message;
    // "/tree/edits/3/at" -> "Edit #4: ..."
    const std::string& loc = d.status.location;
    if (loc.starts_with("/tree/edits/")) {
      const int i = std::atoi(loc.c_str() + 12);
      error_text_ = "Edit #" + std::to_string(i + 1) + ": " + error_text_;
    } else if (!loc.empty()) {
      error_text_ = "At " + loc + ": " + error_text_;
    }
  }
  statuses_ = d.edits;
  edited_ = d.edited;
  stale_ = std::move(r.stale);
  draft_dec_ = d.decision_nodes;
  draft_flop_ = d.chance_nodes;
  if (r.base.total_nodes > 0) {
    base_dec_ = r.base.decision_nodes;
    base_flop_ = r.base.chance_nodes;
  }
  child_dec_.clear();
  child_flop_.clear();
  child_kind_.clear();
  child_pot_type_.clear();
  base_child_dec_.clear();
  base_child_flop_.clear();
  base_node_actions_.clear();
  if (!d.outline.nodes.empty()) {
    const gs::api::OutlineNode& n = d.outline.nodes[0];
    path_ = n.path;
    selector_ = n.selector.empty() ? n.path : n.selector;
    node_kind_ = n.kind;
    node_actor_ = n.actor;
    node_rule_ = n.rule;
    node_pot_type_ = n.pot_type;
    node_pot_ = n.pot;
    node_stacks_.assign(n.stacks.begin(), n.stacks.end());
    node_actions_ = n.actions;
    node_base_actions_ = n.base_actions;
    node_prov_ = n.action_provenance;
    node_edits_.assign(n.edits.begin(), n.edits.end());
    child_dec_.assign(n.actions.size(), 0);
    child_flop_.assign(n.actions.size(), 0);
    child_kind_.assign(n.actions.size(), NodeKind::kTerminalFold);
    child_pot_type_.assign(n.actions.size(), std::string());
    for (size_t c = 1; c < d.outline.nodes.size(); ++c) {
      const gs::api::OutlineNode& x = d.outline.nodes[c];
      if (x.parent != 0 || x.index_in_parent < 0 || size_t(x.index_in_parent) >= n.actions.size()) continue;
      child_dec_[size_t(x.index_in_parent)] = x.subtree_decisions;
      child_flop_[size_t(x.index_in_parent)] = x.subtree_flop_roots;
      child_kind_[size_t(x.index_in_parent)] = x.kind;
      child_pot_type_[size_t(x.index_in_parent)] = x.pot_type;
    }
  }
  base_node_found_ = !r.base.outline.nodes.empty() && r.base.outline.nodes[0].kind == node_kind_;
  if (base_node_found_) {
    const gs::api::OutlineNode& b = r.base.outline.nodes[0];
    base_node_actions_ = b.actions;
    base_child_dec_.assign(b.actions.size(), 0);
    base_child_flop_.assign(b.actions.size(), 0);
    for (size_t c = 1; c < r.base.outline.nodes.size(); ++c) {
      const gs::api::OutlineNode& x = r.base.outline.nodes[c];
      if (x.parent != 0 || x.index_in_parent < 0 || size_t(x.index_in_parent) >= b.actions.size()) continue;
      base_child_dec_[size_t(x.index_in_parent)] = x.subtree_decisions;
      base_child_flop_[size_t(x.index_in_parent)] = x.subtree_flop_roots;
    }
  }
  matches_ = r.probe;
  // The Add size preview: the action the size adds here (or why none).
  if (r.has_preview) {
    preview_error_ = false;
    preview_text_.clear();
    if (r.preview.total_nodes == 0 || r.preview.outline.nodes.empty()) {
      preview_error_ = true;
      preview_text_ = r.preview.status.message.empty() ? "not a size here" : r.preview.status.message;
    } else {
      std::set<std::string> have;
      for (const auto& a : node_actions_) have.insert(a.token);
      for (const auto& a : r.preview.outline.nodes[0].actions)
        if (!have.count(a.token))
          preview_text_ += (preview_text_.empty() ? "→ " : ", ") + std::string(a.kind == ActionKind::kAllIn ? "All-in " : "Raise ") +
                           bb_text(a.street_to);
      if (preview_text_.empty()) {
        preview_text_ = "adds no action here (an offered amount, or at or above the all-in)";
        preview_error_ = true;
      }
    }
  }
  rebuild_scope();
  rebuild_rows();
  rebuild_edit_rows();
  ++revision_;
  if (on_changed) on_changed();
  return true;
}

// ---- The line, the seats, the scope -------------------------------------------------------------------------------

namespace {

struct LineState {
  struct Step {
    int seat = -1;
    char kind = 'F';
    int64_t amount = 0;  // R / A: the bet-to
    bool raised = false;
  };
  std::vector<Step> steps;
  int level = 0;
  std::vector<int> raisers;          // seat per raise, in order
  std::vector<int64_t> raise_to;     // their amounts
  std::vector<bool> raise_allin;
  int limper = -1;
  std::string facing = "unopened";  // unopened, limp, raise, allin
  int in_pot_after = 1;
};

}  // namespace

std::string PreflopTreeEditorModel::position_of_seat_id(const std::string& id) const {
  for (size_t i = 0; i < seat_ids_.size(); ++i)
    if (seat_ids_[i] == id) return i < seat_pos_.size() ? seat_pos_[i] : id;
  return id;
}

std::string PreflopTreeEditorModel::seat_pos(int seat) const {
  return seat >= 0 && size_t(seat) < seat_pos_.size() ? seat_pos_[size_t(seat)] : "Seat " + std::to_string(seat);
}

std::string PreflopTreeEditorModel::bb_text(int64_t chips) const {
  return num_text(double(chips) / (bb_ > 0 ? bb_ : 100.0)) + "bb";
}

namespace {

// The node's state from its line: the selector names the seats and kinds, the C4 path the amounts.
LineState line_state(const std::vector<PfStep>& steps, const std::vector<std::string>& tokens,
                     const std::vector<std::string>& seat_ids, int actor, int64_t bb) {
  LineState s;
  std::vector<bool> folded(seat_ids.size(), false), vol(seat_ids.size(), false), allin(seat_ids.size(), false);
  int64_t current = bb;
  for (size_t i = 0; i < steps.size(); ++i) {
    LineState::Step st;
    for (size_t q = 0; q < seat_ids.size(); ++q)
      if (seat_ids[q] == steps[i].seat) st.seat = int(q);
    st.kind = steps[i].kind;
    st.amount = i < tokens.size() ? token_amount(tokens[i]) : 0;
    const size_t q = st.seat >= 0 ? size_t(st.seat) : seat_ids.size();
    if (st.kind == 'F' && q < folded.size()) folded[q] = true;
    if ((st.kind == 'C' || st.kind == 'R' || st.kind == 'A') && q < vol.size()) vol[q] = true;
    if (st.kind == 'X' && q < vol.size()) vol[q] = true;  // the big blind's option
    if (st.kind == 'A' && q < allin.size()) allin[q] = true;
    if (st.kind == 'C' && s.level == 0 && s.limper < 0) s.limper = st.seat;
    if ((st.kind == 'R' || st.kind == 'A') && st.amount > current) {
      st.raised = true;
      current = st.amount;
      ++s.level;
      s.raisers.push_back(st.seat);
      s.raise_to.push_back(st.amount);
      s.raise_allin.push_back(st.kind == 'A');
    }
    s.steps.push_back(st);
  }
  s.facing = !s.raise_allin.empty() && s.raise_allin.back() ? "allin"
             : s.level >= 1                                   ? "raise"
             : s.limper >= 0                                  ? "limp"
                                                              : "unopened";
  int in = 0;
  for (size_t q = 0; q < seat_ids.size(); ++q)
    if (!folded[q] && (vol[q] || allin[q])) ++in;
  if (actor >= 0 && size_t(actor) < vol.size() && !vol[size_t(actor)] && !allin[size_t(actor)]) ++in;
  s.in_pot_after = in;
  return s;
}

const char* level_name(int level) {
  static const char* k[] = {"open", "3-bet", "4-bet", "5-bet"};
  return k[std::clamp(level - 1, 0, 3)];
}

}  // namespace

std::string PreflopTreeEditorModel::title_of(const std::vector<PfStep>& steps, const std::vector<std::string>& tokens,
                                             const std::string& actor_id) const {
  int actor = -1;
  for (size_t q = 0; q < seat_ids_.size(); ++q)
    if (seat_ids_[q] == actor_id) actor = int(q);
  const LineState s = line_state(steps, tokens, seat_ids_, actor, int64_t(bb_));
  const std::string me = actor >= 0 ? seat_pos(actor) : actor_id;
  const size_t k = s.raisers.size();
  auto what = [&](size_t i) {
    return s.raise_allin[i] ? std::string("all-in") : std::string(level_name(int(i) + 1)) + " " + bb_text(s.raise_to[i]);
  };
  if (k == 0) return s.limper >= 0 ? me + " vs " + seat_pos(s.limper) + " limp" : me + " first in";
  // The callers of the last raise ("BB vs BTN open 2.5bb, SB call": a squeeze spot).
  size_t last = 0;
  for (size_t i = 0; i < s.steps.size(); ++i)
    if (s.steps[i].raised) last = i;
  std::string callers;
  for (size_t i = last + 1; i < s.steps.size(); ++i)
    if (s.steps[i].kind == 'C' && s.steps[i].seat >= 0 && s.steps[i].seat != actor)
      callers += (callers.empty() ? "" : ", ") + seat_pos(s.steps[i].seat);
  if (!callers.empty()) callers = ", " + callers + " call";
  const bool reopened = std::find(s.raisers.begin(), s.raisers.end(), actor) != s.raisers.end();
  if (reopened || k == 1) return me + " vs " + seat_pos(s.raisers.back()) + " " + what(k - 1) + callers;
  std::string t = me + " vs " + seat_pos(s.raisers.front()) + " " + what(0);
  for (size_t i = 1; i < k; ++i) t += ", " + seat_pos(s.raisers[i]) + " " + what(i);
  return t + callers;
}

std::string PreflopTreeEditorModel::node_title() const {
  const std::vector<PfStep> steps = parse_pf_selector(selector_);
  const std::vector<std::string> toks = path_tokens(path_);
  std::string t;
  if (node_kind_ == NodeKind::kDecision) {
    t = title_of(steps, toks, node_actor_ >= 0 && size_t(node_actor_) < seat_ids_.size() ? seat_ids_[size_t(node_actor_)]
                                                                                          : std::string());
    if (const size_t v = t.find(" vs "); v != std::string::npos) t.replace(v, 4, " facing ");
  } else {
    t = node_kind_text();
  }
  t += " · Pot " + bb_text(node_pot_);
  if (node_kind_ == NodeKind::kDecision && node_actor_ >= 0 && size_t(node_actor_) < node_stacks_.size())
    t += " · " + bb_text(node_stacks_[size_t(node_actor_)]) + " behind";
  return t;
}

std::string PreflopTreeEditorModel::node_kind_text() const {
  switch (node_kind_) {
    case NodeKind::kDecision: return {};
    case NodeKind::kChance: return std::string("Flop (") + pot_type_words(node_pot_type_) + ")";
    case NodeKind::kTerminalShowdown: return "All-in showdown";
    case NodeKind::kTerminalFold: return "Hand over (folds)";
  }
  return {};
}

std::string PreflopTreeEditorModel::stats_text() const {
  auto part = [](const char* name, int64_t a, int64_t b) {
    std::string t = std::string(name) + " " + NumberFormat::thousands(a);
    if (a != b) t += " → " + NumberFormat::thousands(b) + " (" + (b > a ? "+" : "−") +
                     NumberFormat::thousands(b > a ? b - a : a - b) + ")";
    return t;
  };
  return part("Decisions", base_dec_, draft_dec_) + " · " + part("Flop roots", base_flop_, draft_flop_);
}

void PreflopTreeEditorModel::rebuild_scope() {
  const std::vector<PfStep> steps = parse_pf_selector(selector_);
  const std::vector<std::string> toks = path_tokens(path_);
  const LineState s = line_state(steps, toks, seat_ids_, node_actor_, int64_t(bb_));
  // Seats: preflop order, what each did on the line.
  seats_.clear();
  std::vector<std::string> last(seat_ids_.size());
  std::vector<SeatChip::State> state(seat_ids_.size(), SeatChip::State::kWaiting);
  for (const auto& st : s.steps) {
    if (st.seat < 0) continue;
    const size_t q = size_t(st.seat);
    switch (st.kind) {
      case 'F': last[q] = "Fold"; state[q] = SeatChip::State::kFolded; break;
      case 'X': last[q] = "Check"; state[q] = SeatChip::State::kActed; break;
      case 'C': last[q] = s.level == 0 ? "Limp" : "Call"; state[q] = SeatChip::State::kActed; break;
      case 'A': last[q] = "All-in " + bb_text(st.amount); state[q] = SeatChip::State::kAllIn; break;
      default: last[q] = "Raise " + bb_text(st.amount); state[q] = SeatChip::State::kActed; break;
    }
  }
  // Calls on the line say what they called ("Call" once the level moved past them is still the seat's last action).
  for (const int q : preflop_order(int(seat_ids_.size()))) {
    SeatChip c;
    c.seat = q;
    c.position = seat_pos(q);
    c.id = seat_ids_[size_t(q)] != c.position ? seat_ids_[size_t(q)] : std::string();
    c.stack = size_t(q) < node_stacks_.size() ? bb_text(node_stacks_[size_t(q)]) : std::string();
    c.action = last[size_t(q)];
    c.state = q == node_actor_ && node_kind_ == NodeKind::kDecision ? SeatChip::State::kToAct : state[size_t(q)];
    c.tip = c.position + (c.stack.empty() ? "" : ", " + c.stack + " behind") +
            (c.action.empty() ? "" : ", " + c.action);
    seats_.push_back(std::move(c));
  }
  // Terms of "similar" (mc21.md §8.2): the actor's position, the situation, the aggressor, the opener, players in.
  const std::vector<PfScopeTerm> before = std::move(terms_);
  terms_.clear();
  term_json_.clear();
  anchors_.clear();
  if (node_kind_ != NodeKind::kDecision || node_actor_ < 0) return;
  const std::string me = seat_pos(node_actor_);
  terms_.push_back({me, true});
  term_json_.push_back(json{{"position", {me}}}.dump());
  if (s.level == 0) {
    terms_.push_back({s.facing == "limp" ? "facing a limp" : "unopened", true});
    term_json_.push_back(json{{"facing", {s.facing}}}.dump());
  } else {
    static const char* kFacing[] = {"facing an open", "facing a 3-bet", "facing a 4-bet", "facing a 5-bet"};
    terms_.push_back({s.facing == "allin" ? "facing an all-in (" + std::string(level_name(s.level)) + ")"
                                          : std::string(kFacing[std::clamp(s.level - 1, 0, 3)]),
                      true});
    term_json_.push_back(json{{"level", s.level}, {"facing", {s.facing}}}.dump());
    const std::string agg = seat_pos(s.raisers.back());
    terms_.push_back({"from " + agg, true});
    term_json_.push_back(json{{"aggressor_position", {agg}}}.dump());
    if (s.level >= 2) {
      const std::string op = seat_pos(s.raisers.front());
      terms_.push_back({"opened by " + op, true});
      term_json_.push_back(json{{"opener_position", {op}}}.dump());
    }
  }
  if (s.in_pot_after >= 2) {
    if (s.in_pot_after == 2) {
      terms_.push_back({"heads-up", true});
      term_json_.push_back(json{{"in_pot_after_lte", 2}}.dump());
    } else {
      terms_.push_back({std::to_string(s.in_pot_after) + " players in", true});
      term_json_.push_back(json{{"in_pot_after_gte", s.in_pot_after}, {"in_pot_after_lte", s.in_pot_after}}.dump());
    }
  }
  // Keep the user's dropped terms while the node keeps its terms (labels equal).
  if (before.size() == terms_.size()) {
    bool same = true;
    for (size_t i = 0; i < terms_.size() && same; ++i) same = before[i].label == terms_[i].label;
    if (same)
      for (size_t i = 0; i < terms_.size(); ++i) terms_[i].on = before[i].on;
  }
  // Anchors of "in this line": the raises on the line (default the first), then this spot.
  for (size_t i = 0; i < s.steps.size(); ++i) {
    if (!s.steps[i].raised) continue;
    // The node after the raise: the subtree of that raise size only (the raiser's decision would also cover its
    // other sizes).
    std::vector<PfStep> prefix(steps.begin(), steps.begin() + long(i + 1));
    PfAnchor a;
    a.selector = pf_selector_text(prefix);
    a.label = "From " + seat_pos(s.steps[i].seat) + "'s " +
              (s.steps[i].kind == 'A' ? std::string("all-in") : std::string(level_name(int(anchors_.size()) + 1))) +
              " to " + bb_text(s.steps[i].amount);
    anchors_.push_back(std::move(a));
  }
  anchors_.push_back({"From this spot", selector_});
  if (anchor_ >= anchors_.size()) anchor_ = 0;
}

void PreflopTreeEditorModel::set_scope(PfEditScope s) {
  if (s == scope_) return;
  scope_ = s;
  matches_ = -1;
  submit();
}

void PreflopTreeEditorModel::set_term(size_t i, bool on) {
  if (i >= terms_.size() || terms_[i].on == on) return;
  terms_[i].on = on;
  matches_ = -1;
  submit();
}

void PreflopTreeEditorModel::set_anchor(size_t i) {
  if (i >= anchors_.size() || i == anchor_) return;
  anchor_ = i;
  matches_ = -1;
  submit();
}

std::string PreflopTreeEditorModel::when_json() const {
  json w = json::object();
  for (size_t i = 0; i < terms_.size() && i < term_json_.size(); ++i)
    if (terms_[i].on) w.update(json::parse(term_json_[i]));
  return w.empty() ? std::string() : w.dump();
}

std::string PreflopTreeEditorModel::at_for_scope() const {
  switch (scope_) {
    case PfEditScope::kThisSpot: return selector_;
    case PfEditScope::kInLine: return anchor_ < anchors_.size() ? anchors_[anchor_].selector : std::string();
    case PfEditScope::kSimilar: return {};
  }
  return {};
}

std::string PreflopTreeEditorModel::scope_text() const {
  if (scope_ == PfEditScope::kThisSpot) return "this spot only: " + pf_selector_text(parse_pf_selector(selector_));
  std::string t;
  for (const auto& x : terms_)
    if (x.on) t += (t.empty() ? "" : " · ") + x.label;
  if (t.empty()) return "Pick at least one term";
  t = "similar = " + t;
  if (scope_ == PfEditScope::kInLine && anchor_ < anchors_.size()) t += " · " + anchors_[anchor_].label;
  t += "   " + (busy_ || matches_ < 0 ? std::string("counting…")
                                    : "matches " + plural(matches_, "decision", "decisions"));
  return t;
}

std::string PreflopTreeEditorModel::pattern_text(const std::string& when) const {
  const json w = json::parse(when, nullptr, false);
  if (!w.is_object()) return when;
  std::string t;
  auto add = [&](const std::string& x) { t += (t.empty() ? "" : " · ") + x; };
  auto list = [](const json& v) {
    std::string s;
    if (v.is_array())
      for (const auto& x : v) s += (s.empty() ? "" : " / ") + (x.is_string() ? x.get<std::string>() : x.dump());
    else if (v.is_string())
      s = v.get<std::string>();
    return s;
  };
  if (w.contains("position")) add(list(w["position"]));
  if (w.contains("seat")) add(list(w["seat"]));
  const int level = w.contains("level") && w["level"].is_number_integer() ? w["level"].get<int>() : -1;
  const std::string facing = w.contains("facing") ? list(w["facing"]) : std::string();
  if (level >= 1) {
    static const char* kFacing[] = {"facing an open", "facing a 3-bet", "facing a 4-bet", "facing a 5-bet"};
    add(facing == "allin" ? "facing an all-in" : kFacing[std::clamp(level - 1, 0, 3)]);
  } else if (!facing.empty()) {
    add(facing == "unopened" ? "unopened" : facing == "limp" ? "facing a limp" : "facing " + facing);
  }
  if (w.contains("aggressor_position")) add("from " + list(w["aggressor_position"]));
  if (w.contains("opener_position")) add("opened by " + list(w["opener_position"]));
  const int lte = w.contains("in_pot_after_lte") && w["in_pot_after_lte"].is_number_integer() ? w["in_pot_after_lte"].get<int>() : -1;
  const int gte = w.contains("in_pot_after_gte") && w["in_pot_after_gte"].is_number_integer() ? w["in_pot_after_gte"].get<int>() : -1;
  if (lte == 2 && gte <= 2) add("heads-up");
  else if (lte > 0 && gte == lte) add(std::to_string(lte) + " players in");
  else if (gte > 0) add(std::to_string(gte) + "+ players in");
  else if (lte > 0) add("up to " + std::to_string(lte) + " players in");
  for (const auto& [k, v] : w.items())
    if (k != "position" && k != "seat" && k != "level" && k != "facing" && k != "aggressor_position" &&
        k != "opener_position" && k != "in_pot_after_lte" && k != "in_pot_after_gte")
      add(k + " " + v.dump());
  return t.empty() ? "every decision" : t;
}

// ---- Rows ------------------------------------------------------------------------------------------------------

void PreflopTreeEditorModel::rebuild_rows() {
  rows_.clear();
  if (node_kind_ != NodeKind::kDecision) return;
  const std::vector<PfStep> steps = parse_pf_selector(selector_);
  const LineState ls = line_state(steps, path_tokens(path_), seat_ids_, node_actor_, int64_t(bb_));
  node_capped_ = ls.in_pot_after > max_players_;
  std::map<std::string, size_t> base_idx;  // the document's node: token -> action
  for (size_t i = 0; i < base_node_actions_.size(); ++i) base_idx[base_node_actions_[i].token] = i;
  std::set<std::string> rules_alone;  // the rules alone (filled where an edit changed the node)
  for (const auto& a : node_base_actions_) rules_alone.insert(a.token);
  auto label_of = [&](const gs::api::Action& a) -> std::string {
    switch (a.kind) {
      case ActionKind::kFold: return "Fold";
      case ActionKind::kCheck: return "Check";
      case ActionKind::kCall:
        return a.label == "Limp" || a.label == "Complete" ? a.label : "Call " + bb_text(a.street_to);
      case ActionKind::kAllIn: return "All-in " + bb_text(a.street_to);
      default: return "Raise " + bb_text(a.street_to);
    }
  };
  auto source_of = [&](size_t i, bool& edited, std::string& note) {
    std::string t;
    if (i >= node_prov_.size()) return t;
    std::string first_expr;
    for (const gs::api::SizeSource& s : node_prov_[i].sources) {
      std::string x;
      switch (s.kind) {
        case gs::api::SizeSourceKind::kPreflopRule:
          x = s.rule_index >= 0 ? "Rule " + std::to_string(s.rule_index + 1) +
                                      (size_t(s.rule_index) < draft_rule_words().size() ? " · " + draft_rule_words()[size_t(s.rule_index)]
                                                                                 : std::string())
                                : std::string("Default rule");
          break;
        case gs::api::SizeSourceKind::kPreflopCap:
          x = node_capped_ ? (max_players_ == 2 ? "Heads-up cap" : "Players cap (" + std::to_string(max_players_) + " postflop)")
                           : "Betting rules (always offered)";
          break;
        case gs::api::SizeSourceKind::kEditSetMenu:
        case gs::api::SizeSourceKind::kEditAddSize:
          edited = true;
          x = "Edit #" + std::to_string(s.edit_index + 1) + " · this spot";
          break;
        case gs::api::SizeSourceKind::kEditPattern: {
          edited = true;
          std::string w;
          if (s.edit_index >= 0 && size_t(s.edit_index) < draft_.edits.size()) {
            const ojson e = parse_obj(draft_.edits[size_t(s.edit_index)]);
            if (e.contains("when")) w = pattern_text(e["when"].dump());
          }
          x = "Every " + (w.empty() ? std::string("similar spot") : w) + " (edit #" + std::to_string(s.edit_index + 1) + ")";
          break;
        }
        default:
          x = "Configured";
          break;
      }
      if (!s.expr.empty()) x += " · " + s.expr;
      if (s.merged && !first_expr.empty())
        note += (note.empty() ? "" : "; ") + std::string("same amount as ") + first_expr;
      if (s.clamped_min) note += (note.empty() ? "" : "; ") + std::string("raised to the minimum raise");
      if (s.clamped_max) note += (note.empty() ? "" : "; ") + std::string("the pot-limit maximum");
      if (first_expr.empty()) first_expr = s.expr.empty() ? x : s.expr;
      if (!s.merged) t += (t.empty() ? "" : "; ") + x;
    }
    return t;
  };
  int offered = 0;
  for (size_t i = 0; i < node_actions_.size(); ++i) {
    const gs::api::Action& a = node_actions_[i];
    PfActionRow r;
    r.token = a.token;
    r.label = label_of(a);
    if (a.kind == ActionKind::kRaise || a.kind == ActionKind::kAllIn)
      r.pot_text = std::to_string(int(std::lround(a.pot_fraction * 100))) + "% pot";
    r.source = source_of(i, r.edited, r.note);
    r.offered = true;
    if (!rules_alone.empty() && !rules_alone.count(a.token)) r.edited = true;
    const NodeKind ck = i < child_kind_.size() ? child_kind_[i] : NodeKind::kTerminalFold;
    r.steppable = ck == NodeKind::kDecision;
    r.tail = ck == NodeKind::kChance ? std::string("flop · ") + pot_type_words(child_pot_type_[i])
             : ck == NodeKind::kTerminalShowdown ? "showdown"
             : ck == NodeKind::kTerminalFold     ? "hand over"
                                                 : "";
    const int64_t d = i < child_dec_.size() ? child_dec_[i] : 0, f = i < child_flop_.size() ? child_flop_[i] : 0;
    const auto b = base_idx.find(a.token);
    if (b != base_idx.end() && base_node_found_) {
      const int64_t bd = base_child_dec_[b->second], bf = base_child_flop_[b->second];
      r.changed = bd != d || bf != f;
      if (!r.changed)
        r.below = d > 0 ? plural(d, "decision", "decisions") + (f > 0 ? " · " + plural(f, "flop root", "flop roots") : "") : "";
      else
        r.below = signed_count(d - bd, "decision", "decisions") +
                  (f != bf ? " · " + signed_count(f - bf, "flop root", "flop roots") : "");
    } else {
      r.changed = true;  // new here (vs the document)
      r.below = d > 0 ? "+" + plural(d, "decision", "decisions") + (f > 0 ? " · " + plural(f, "flop root", "flop roots") : "")
                      : ck == NodeKind::kChance ? "+1 flop root" : "new";
    }
    ++offered;
    rows_.push_back(std::move(r));
  }
  // Removed by an edit: what the rules alone give that the node lacks (struck, to re-check).
  for (const auto& a : node_base_actions_) {
    bool here = false;
    for (const auto& x : node_actions_) here = here || x.token == a.token;
    if (here) continue;
    PfActionRow r;
    r.token = a.token;
    r.label = label_of(a);
    r.struck = true;
    r.edited = true;
    r.source = "Removed by an edit";
    const auto b = base_idx.find(a.token);
    if (b != base_idx.end() && base_node_found_) {
      r.changed = true;
      const int64_t bd = base_child_dec_[b->second], bf = base_child_flop_[b->second];
      r.below = bd > 0   ? signed_count(-bd, "decision", "decisions") + (bf > 0 ? " · " + signed_count(-bf, "flop root", "flop roots") : "")
                : bf > 0 ? signed_count(-bf, "flop root", "flop roots")
                         : "removed";
    }
    rows_.push_back(std::move(r));
  }
  // Rows the rules forbid here, shown with the reason (mc21.md §8.2).
  bool has_call = false, has_fold = false;
  for (const auto& r : rows_) {
    has_call = has_call || (!r.token.empty() && r.token[0] == 'C');
    has_fold = has_fold || r.token == "F";
  }
  const bool limps_on = draft_.open_limps.value_or(open_limps_base_);
  const std::string me = seat_pos(node_actor_);
  if (!has_call && node_capped_ && has_fold) {
    PfActionRow r;
    r.label = "Call";
    r.disabled_row = true;
    r.note = "not offered here: a call would bring one more player into the pot than the flop allows (the cap)";
    rows_.push_back(std::move(r));
  } else if (!has_call && ls.level == 0 && me != "SB" && me != "BB") {
    PfActionRow r;
    r.label = "Limp";
    if (limps_on) {
      r.enabled = !read_only_;
      r.note = "open limps are on: check it to let " + me + " limp here";
    } else {
      r.disabled_row = true;
      r.offer_open_limps = !read_only_;
      r.note = "open limps are off (only the small blind completes)";
    }
    rows_.push_back(std::move(r));
  }
  std::stable_sort(rows_.begin(), rows_.end(), [](const PfActionRow& a, const PfActionRow& b) {
    const char ka = a.token.empty() ? 'C' : a.token[0], kb = b.token.empty() ? 'C' : b.token[0];
    if (kind_order(ka) != kind_order(kb)) return kind_order(ka) < kind_order(kb);
    return token_amount(a.token) < token_amount(b.token);
  });
  for (auto& r : rows_) {
    if (r.disabled_row || r.token.empty()) continue;
    r.enabled = !read_only_ && (r.struck || offered > 1);
  }
}

void PreflopTreeEditorModel::rebuild_edit_rows() {
  edit_rows_.clear();
  std::map<std::string, const gs::api::PreflopEditedNode*> by_path;
  for (const auto& e : edited_) by_path[e.path] = &e;
  for (size_t i = 0; i < draft_.edits.size(); ++i) {
    const ojson e = parse_obj(draft_.edits[i]);
    PfEditRow r;
    r.index = int(i);
    const std::string op = str_member(e, "op");
    const bool pattern = e.contains("when");
    r.kind = pattern ? 3 : op == "set_menu" ? 0 : op == "add_size" ? 1 : 2;
    r.badge = pattern ? "Pattern" : op == "set_menu" ? "Menu" : op == "add_size" ? "Add" : "Remove";
    r.scope = pattern ? (e.contains("at") ? "In this line" : "Every similar spot") : "This spot";
    const gs::api::PreflopEditStatus* st = i < statuses_.size() ? &statuses_[i] : nullptr;
    // Title: the spot (node edits) or the pattern's terms.
    if (pattern) {
      r.title = "Every " + pattern_text(e["when"].dump());
      if (e.contains("at")) r.title += " · in the line at " + str_member(e, "at");
    } else if (st && !st->path.empty()) {
      const auto it = by_path.find(st->path);
      const std::string actor =
          it != by_path.end() && it->second->actor >= 0 && size_t(it->second->actor) < seat_ids_.size()
              ? seat_ids_[size_t(it->second->actor)]
              : std::string();
      r.title = actor.empty() ? st->selector : title_of(parse_pf_selector(st->selector), path_tokens(st->path), actor);
    } else {
      r.title = "At " + str_member(e, "at");
    }
    // Summary: the op.
    if (op == "set_menu") {
      std::string t;
      if (e.contains("allow") && e["allow"].is_array()) {
        std::string a;
        for (const auto& x : e["allow"]) a += (a.empty() ? "" : ", ") + (x.is_string() ? x.get<std::string>() : x.dump());
        t = "actions: " + a;
      }
      if (e.contains("raise") && e["raise"].is_array()) {
        std::string z;
        for (const auto& x : e["raise"]) z += (z.empty() ? "" : ", ") + (x.is_string() ? x.get<std::string>() : x.dump());
        t += (t.empty() ? "" : " · ") + (z.empty() ? std::string("no sized raises") : "sizes " + z);
      }
      r.summary = t;
    } else if (op == "add_size") {
      r.summary = "add " + str_member(e, "size");
    } else {
      const std::string a = str_member(e, "action");
      const std::vector<PfStep> ps = parse_pf_selector(a);
      std::string w = ps.empty() ? a : kind_word(ps[0].kind);
      if (!ps.empty() && ps[0].kind == 'R' && ps[0].rank > 0)
        w += " " + std::to_string(ps[0].rank) + " of " + std::to_string(ps[0].count);
      r.summary = "remove " + w;
    }
    if (const std::string note = str_member(e, "note"); !note.empty()) r.summary += " · " + note;
    if (st) {
      r.stale = st->status == "stale";
      r.error = st->status == "error";
      r.status = st->status == "applied"     ? (pattern ? "applied at " + plural(st->decisions, "spot", "spots") : "applied")
                 : st->status == "no_effect" ? "no effect"
                 : st->status == "unmatched" ? "matches no spot"
                                             : st->status;
      r.message = st->message;
      if (!pattern && !st->path.empty()) {
        r.path = st->path;
      } else if (r.stale && st->stale_step >= 0 && e.contains("at")) {
        const std::vector<PfStep> steps = parse_pf_selector(str_member(e, "at"));
        r.path = pf_selector_text(std::vector<PfStep>(steps.begin(), steps.begin() + std::min<long>(st->stale_step, long(steps.size()))));
      } else if (pattern) {
        for (const auto& x : edited_)
          if (std::find(x.edits.begin(), x.edits.end(), int32_t(i)) != x.edits.end()) {
            r.path = x.path;
            break;
          }
      }
      r.here = (!pattern && st->selector == selector_ && !st->selector.empty()) ||
               std::find(node_edits_.begin(), node_edits_.end(), int32_t(i)) != node_edits_.end();
    }
    for (const auto& s : stale_)
      if (s.index == int(i)) {
        r.candidates = s.candidates;
        r.preselect = s.preselect;
      }
    edit_rows_.push_back(std::move(r));
  }
}

std::vector<PfEditRow> PreflopTreeEditorModel::filtered_edits(PfEditFilter f) const {
  std::vector<PfEditRow> out;
  for (const auto& r : edit_rows_) {
    const bool keep = f == PfEditFilter::kAll || (f == PfEditFilter::kThisSpot && r.here) ||
                      (f == PfEditFilter::kPatterns && r.kind == 3) || (f == PfEditFilter::kStale && (r.stale || r.error));
    if (keep) out.push_back(r);
  }
  return out;
}

int PreflopTreeEditorModel::stale_count() const {
  int n = 0;
  for (const auto& s : statuses_) n += s.status == "stale" || s.status == "error" ? 1 : 0;
  return n;
}

// ---- Navigation ----------------------------------------------------------------------------------------------------

bool PreflopTreeEditorModel::take_action(size_t row) {
  if (view_pending_ || row >= rows_.size() || !rows_[row].offered || !rows_[row].steppable) return false;
  path_ = path_ == "-" ? rows_[row].token : path_ + "/" + rows_[row].token;
  selector_ = path_;  // resolved by the answer
  preview_size_.clear();
  preview_text_.clear();
  submit();
  return true;
}

bool PreflopTreeEditorModel::back() {
  if (path_ == "-" || path_.empty()) return false;
  const size_t s = path_.rfind('/');
  path_ = s == std::string::npos ? "-" : path_.substr(0, s);
  selector_ = path_;
  preview_size_.clear();
  preview_text_.clear();
  submit();
  return true;
}

bool PreflopTreeEditorModel::root() {
  if (path_ == "-") return false;
  path_ = selector_ = "-";
  preview_size_.clear();
  preview_text_.clear();
  submit();
  return true;
}

bool PreflopTreeEditorModel::navigate(const std::string& where) {
  if (where.empty()) return false;
  path_ = selector_ = preflop_target(where);
  preview_size_.clear();
  preview_text_.clear();
  submit();
  return true;
}

void PreflopTreeEditorModel::request_spots() {
  if (spots_busy_ || spots_rev_ == revision_draft_) return;
  spots_busy_ = true;
  const uint64_t rev = revision_draft_;
  const std::string spot = draft_spot_json();
  const double bb = bb_;
  std::shared_ptr<Shared> sh = shared_;
  UiPoster post = post_;
  ++revision_;
  if (on_changed) on_changed();
  worker_->submit([this, sh, post, spot, bb, rev] {
    if (!sh->alive) return;
    // The whole outline once (Spots ▾ only), then the walk over it in memory.
    gs::api::TreeDescription d = gs::api::describe_tree(spot, "-", -1);
    std::unordered_map<std::string, size_t> at;
    for (size_t i = 0; i < d.outline.nodes.size(); ++i) at[d.outline.nodes[i].path] = i;
    auto header = [&](const gs::api::OutlineNode& n) {
      gs::api::NodeHeader h;
      h.path = n.path;
      h.kind = n.kind;
      h.street = n.street;
      h.actor = n.actor;
      h.pot = n.pot;
      h.stacks = n.stacks;
      h.committed = n.committed;
      h.actions = n.actions;
      return h;
    };
    auto line_of = [&](const std::string& path) {
      gs::api::LineResult r;
      const auto it = at.find(path);
      if (it == at.end()) {
        r.status = {gs::api::Code::kNotFound, "no such node", path};
        return r;
      }
      const std::vector<std::string> toks = path_tokens(path);
      std::string p = "-";
      for (size_t k = 0; k <= toks.size(); ++k) {
        const auto x = at.find(p);
        if (x == at.end()) break;
        gs::api::NodeHeader h = header(d.outline.nodes[x->second]);
        if (k < toks.size())
          for (size_t a = 0; a < h.actions.size(); ++a)
            if (h.actions[a].token == toks[k]) h.taken = int32_t(a);
        r.nodes.push_back(std::move(h));
        if (k < toks.size()) p = p == "-" ? toks[k] : p + "/" + toks[k];
      }
      return r;
    };
    std::vector<SpotEntry> list = preflop_spot_list(line_of, 4, 4000, [&] { return !sh->alive; }, bb);
    post([this, sh, rev, list = std::move(list)]() mutable {
      if (!sh->alive) return;
      spots_busy_ = false;
      spots_ = std::move(list);
      spots_rev_ = rev;
      ++revision_;
      if (on_changed) on_changed();
    });
  });
}

bool PreflopTreeEditorModel::choose_spot(size_t index) {
  if (index >= spots_.size()) return false;
  return navigate(spots_[index].path);
}

// ---- Ops -----------------------------------------------------------------------------------------------------------

void PreflopTreeEditorModel::stage(Draft next, const std::string& status) {
  next.edits = normal_edit_order(next.edits);
  past_.push_back(draft_);
  future_.clear();
  draft_ = std::move(next);
  status_text_ = status;
  ++revision_draft_;
  submit();
}

std::optional<std::string> PreflopTreeEditorModel::op_json(std::string op, const std::string& field,
                                                           const std::string& value) const {
  ojson e = ojson::object();
  e["op"] = op;
  const std::string at = at_for_scope();
  if (scope_ != PfEditScope::kThisSpot) {
    const std::string w = when_json();
    if (w.empty()) return std::nullopt;
    if (!at.empty()) e["at"] = at;
    e["when"] = ojson::parse(w);
  } else {
    if (at.empty()) return std::nullopt;
    e["at"] = at;
  }
  if (!field.empty()) {
    const ojson v = ojson::parse(value, nullptr, false);
    e[field] = v.is_discarded() ? ojson(value) : v;
  }
  return e.dump();
}

bool PreflopTreeEditorModel::toggle_action(size_t row) {
  if (!can_edit() || row >= rows_.size() || node_kind_ != NodeKind::kDecision) return false;
  const PfActionRow r = rows_[row];
  if (r.disabled_row) return r.offer_open_limps ? turn_on_open_limps() : false;
  if (!r.enabled) return false;
  Draft next = draft_;
  const char k = r.token.empty() ? 'C' : r.token[0];
  // Node edits at this node (no `when`), by index.
  std::vector<size_t> node_ops;
  for (size_t i = 0; i < draft_.edits.size(); ++i) {
    const ojson e = parse_obj(draft_.edits[i]);
    if (!e.contains("when") && i < statuses_.size() && statuses_[i].selector == selector_) node_ops.push_back(i);
  }
  // Raise removes name a rank among the node's sized raises before raise removes (spot_v2.md §5.9 step 5): the
  // offered ones and the struck ones, edit-added sizes included.
  const std::vector<std::string> step4 = step4_raises();
  const int n4 = int(step4.size());
  auto rank_of = [&](const std::string& token) {
    for (size_t i = 0; i < step4.size(); ++i)
      if (step4[i] == token) return int(i) + 1;
    return 0;
  };
  auto remove_action_text = [&](int rank) { return n4 == 1 ? std::string("R") : "R" + std::to_string(rank) + "of" + std::to_string(n4); };
  std::string status;
  if (r.offered) {
    if (scope_ == PfEditScope::kThisSpot) {
      // An add_size of this node that alone gives the action: the edit goes instead of a remove on top of it.
      size_t idx = 0;
      for (; idx < node_actions_.size(); ++idx)
        if (node_actions_[idx].token == r.token) break;
      int only_add = -1;
      if (idx < node_prov_.size() && node_prov_[idx].sources.size() == 1 &&
          node_prov_[idx].sources[0].kind == gs::api::SizeSourceKind::kEditAddSize)
        only_add = node_prov_[idx].sources[0].edit_index;
      if (only_add >= 0 && std::find(node_ops.begin(), node_ops.end(), size_t(only_add)) != node_ops.end()) {
        next.edits.erase(next.edits.begin() + only_add);
        return stage_keeping_ranks(std::move(next), "Removed " + r.label + " (its Add size edit went)");
      } else {
        const std::string action = k == 'R' ? remove_action_text(rank_of(r.token)) : std::string(1, k);
        const auto e = op_json("remove_action", "action", json(action).dump());
        if (!e) return false;
        next.edits.push_back(*e);
        status = "Removed " + r.label + " at this spot";
      }
    } else {
      std::optional<std::string> e;
      if (k == 'R') {
        // A pattern takes kinds only: the sizes it keeps are the node's others (mc21.md §3.2).
        json keep = json::array();
        for (size_t i = 0; i < node_actions_.size(); ++i) {
          const auto& a = node_actions_[i];
          if (a.kind != ActionKind::kRaise || a.token == r.token) continue;
          std::string expr;
          if (i < node_prov_.size())
            for (const auto& s : node_prov_[i].sources)
              if (!s.expr.empty()) {
                expr = s.expr;
                break;
              }
          keep.push_back(expr.empty() ? bb_text(a.street_to) : expr);
        }
        e = op_json("set_menu", "raise", keep.dump());
      } else {
        e = op_json("remove_action", "action", json(std::string(1, k)).dump());
      }
      if (!e) {
        status_text_ = "Pick at least one term of the pattern";
        ++revision_;
        if (on_changed) on_changed();
        return false;
      }
      next.edits.push_back(*e);
      status = "Removed " + r.label + " at every similar spot";
    }
  } else {
    // Re-check: a node remove that took it out goes; else an edit at this spot gives it back.
    int found = -1;
    for (const size_t i : node_ops) {
      const ojson e = parse_obj(draft_.edits[i]);
      if (str_member(e, "op") != "remove_action") continue;
      const std::string a = str_member(e, "action");
      if (k != 'R' && a == std::string(1, k)) found = int(i);
      if (k == 'R' && action_rank(a) > 0 && r.struck && rank_of(r.token) == action_rank(a)) found = int(i);
    }
    if (found >= 0) {
      next.edits.erase(next.edits.begin() + found);
      status = "Restored " + r.label + " (the remove went)";
    } else {
      ojson e = {{"op", "set_menu"}, {"at", selector_}};
      if (k == 'R') {
        e = {{"op", "add_size"}, {"at", selector_}, {"size", bb_text(token_amount(r.token))}};
      } else {
        std::set<char> kinds;
        for (const auto& a : node_actions_) kinds.insert(kind_of(a));
        kinds.insert(k);
        json allow = json::array();
        for (const char c : {'F', 'X', 'C', 'R', 'A'})
          if (kinds.count(c)) allow.push_back(allow_token(c));
        e["allow"] = ojson::parse(allow.dump());
      }
      next.edits.push_back(e.dump());
      if (k == 'R') return stage_keeping_ranks(std::move(next), "Added " + r.label + " at this spot");
      status = "Added " + r.label + " at this spot";
    }
  }
  stage(std::move(next), status);
  return true;
}

// The node's sized raises before raise removes, by amount: the offered ones and the struck ones.
std::vector<std::string> PreflopTreeEditorModel::step4_raises() const {
  std::vector<std::pair<int64_t, std::string>> v;
  for (const auto& a : node_actions_)
    if (a.kind == ActionKind::kRaise) v.push_back({token_amount(a.token), a.token});
  for (const auto& r : rows_)
    if (r.struck && !r.token.empty() && r.token[0] == 'R') v.push_back({token_amount(r.token), r.token});
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
  std::vector<std::string> out;
  for (auto& x : v) out.push_back(std::move(x.second));
  return out;
}

// Stages a change of the node's sizes (an add, an add removed) with the node's raise removes renamed for the new
// list, so each keeps naming the size it removed (mc21b review: an added size shifts R<k>of<n>). The new list is
// compiled on the worker (one depth-0 query), then the change is staged.
bool PreflopTreeEditorModel::stage_keeping_ranks(Draft next, const std::string& status) {
  const std::vector<std::string> step4 = step4_raises();
  std::vector<std::pair<size_t, int64_t>> targets;  // index in next.edits -> the amount it removes
  std::vector<std::string> without;
  for (size_t i = 0; i < next.edits.size(); ++i) {
    const ojson e = parse_obj(next.edits[i]);
    const int rk = action_rank(str_member(e, "action"));
    if (!e.contains("when") && str_member(e, "op") == "remove_action" && str_member(e, "at") == selector_ && rk > 0 &&
        size_t(rk) <= step4.size()) {
      targets.push_back({i, token_amount(step4[size_t(rk) - 1])});
      continue;
    }
    without.push_back(next.edits[i]);
  }
  if (targets.empty()) {
    stage(std::move(next), status);
    return true;
  }
  checking_ = true;
  const uint64_t rev = revision_draft_;
  const std::string spot = spot_for(without), at = selector_;
  std::shared_ptr<Shared> sh = shared_;
  UiPoster post = post_;
  ++revision_;
  if (on_changed) on_changed();
  worker_->submit([this, sh, post, spot, at, rev, next = std::move(next), targets, status]() mutable {
    if (!sh->alive) return;
    const gs::api::TreeDescription d = gs::api::describe_tree(spot, at, 0);
    std::vector<int64_t> list;
    if (!d.outline.nodes.empty())
      for (const auto& a : d.outline.nodes[0].actions)
        if (a.kind == ActionKind::kRaise) list.push_back(token_amount(a.token));
    for (const auto& [i, amount] : targets) {
      const auto it = std::find(list.begin(), list.end(), amount);
      if (it == list.end()) continue;  // the size is gone: the remove goes stale (Re-anchor ▾)
      const int rank = int(it - list.begin()) + 1, n = int(list.size());
      ojson e = parse_obj(next.edits[i]);
      e["action"] = n == 1 ? std::string("R") : "R" + std::to_string(rank) + "of" + std::to_string(n);
      next.edits[i] = e.dump();
    }
    post([this, sh, rev, next = std::move(next), status]() mutable {
      if (!sh->alive) return;
      checking_ = false;
      if (revision_draft_ != rev) return;
      stage(std::move(next), status);
    });
  });
  return true;
}

bool PreflopTreeEditorModel::add_size(const std::string& text) {
  if (!can_edit() || node_kind_ != NodeKind::kDecision) return false;
  const std::string t = trim(text);
  if (const std::string err = check_size(t); !err.empty()) {
    status_text_ = "Add size: " + err;
    preview_error_ = true;
    preview_text_ = err;
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  const auto e = op_json("add_size", "size", json(t).dump());
  if (!e) {
    status_text_ = "Pick at least one term of the pattern";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  Draft next = draft_;
  next.edits.push_back(*e);
  preview_size_.clear();
  preview_text_.clear();
  return stage_keeping_ranks(std::move(next),
                             "Added " + t + (scope_ == PfEditScope::kThisSpot ? " at this spot" : " at every similar spot"));
}

void PreflopTreeEditorModel::preview_size(const std::string& text) {
  if (trim(text) == trim(preview_size_)) return;
  preview_size_ = text;
  preview_error_ = false;
  preview_text_.clear();
  const std::string t = trim(text);
  if (!t.empty()) {
    if (const std::string err = check_size(t); !err.empty()) {
      preview_error_ = true;
      preview_text_ = err;
      ++revision_;
      if (on_changed) on_changed();
      return;
    }
  }
  if (t.empty()) {
    ++revision_;
    if (on_changed) on_changed();
    return;
  }
  submit({}, true);
}

bool PreflopTreeEditorModel::reset_spot() {
  if (!can_edit()) return false;
  Draft next = draft_;
  std::vector<std::string> keep;
  for (size_t i = 0; i < draft_.edits.size(); ++i) {
    const ojson e = parse_obj(draft_.edits[i]);
    const bool here = !e.contains("when") && i < statuses_.size() && statuses_[i].selector == selector_ &&
                      !selector_.empty();
    if (!here) keep.push_back(draft_.edits[i]);
  }
  if (keep.size() == draft_.edits.size()) return false;
  next.edits = std::move(keep);
  stage(std::move(next), "This spot follows the rules again");
  return true;
}

bool PreflopTreeEditorModel::turn_on_open_limps() {
  if (!can_edit() || draft_.open_limps.value_or(open_limps_base_)) return false;
  Draft next = draft_;
  next.open_limps = true;
  stage(std::move(next), "Open limps on (written with Apply)");
  return true;
}

bool PreflopTreeEditorModel::remove_edits(std::vector<size_t> indices) {
  if (!can_edit()) return false;
  return remove_now(std::move(indices));
}

// By index, so it holds while a view query is in flight (the question's answer: the list did not change).
bool PreflopTreeEditorModel::remove_now(std::vector<size_t> indices) {
  if (read_only_ || indices.empty()) return false;
  std::sort(indices.begin(), indices.end());
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
  Draft next = draft_;
  for (auto it = indices.rbegin(); it != indices.rend(); ++it)
    if (*it < next.edits.size()) next.edits.erase(next.edits.begin() + long(*it));
  if (next == draft_) return false;
  stage(std::move(next), indices.size() == 1 ? "Removed edit #" + std::to_string(indices[0] + 1)
                                              : "Removed " + std::to_string(indices.size()) + " edits");
  return true;
}

bool PreflopTreeEditorModel::delete_edit(size_t index) {
  if (!can_edit() || index >= draft_.edits.size()) return false;
  // Edits that resolve now but would go stale without this one sit below a size it adds: ask (mc21.md §8.3).
  std::vector<std::string> cand = draft_.edits;
  cand.erase(cand.begin() + long(index));
  const std::string spot = spot_for(cand);
  std::vector<bool> was_stale(draft_.edits.size(), false);
  for (size_t i = 0; i < statuses_.size() && i < was_stale.size(); ++i)
    was_stale[i] = statuses_[i].status == "stale" || statuses_[i].status == "error";
  // Its own check (not the view's epoch): navigating or typing a size meanwhile does not drop the delete; the edits
  // cannot change meanwhile (can_edit()).
  checking_ = true;
  const uint64_t rev = revision_draft_;
  std::shared_ptr<Shared> sh = shared_;
  UiPoster post = post_;
  ++revision_;
  if (on_changed) on_changed();
  worker_->submit([this, sh, post, spot, index, was_stale, rev] {
    if (!sh->alive) return;
    const gs::api::TreeDescription d = gs::api::describe_tree(spot, "-", 0);
    std::vector<size_t> also;
    for (size_t j = 0; j < d.edits.size(); ++j) {
      const size_t orig = j < index ? j : j + 1;
      if ((d.edits[j].status == "stale") && orig < was_stale.size() && !was_stale[orig]) also.push_back(orig);
    }
    post([this, sh, rev, index, also] {
      if (!sh->alive) return;
      checking_ = false;
      if (revision_draft_ != rev) return;
      if (also.empty()) {
        remove_edits({index});
        return;
      }
      PfQuestion q;
      q.index = index;
      q.also = also;
      q.message = "Also remove the " + plural(int64_t(also.size()), "edit", "edits") + " below it?";
      q.detail = "Edit #" + std::to_string(index + 1) + " adds the line " +
                 (also.size() == 1 ? "another edit sits on" : "other edits sit on") +
                 "; without it they no longer match a spot (Build is blocked until they are re-anchored or removed).";
      q.accept = also.size() == 1 ? "Remove Both" : "Remove All " + std::to_string(also.size() + 1);
      q.destructive = "Only This One";
      question_ = q;
      ++revision_;
      if (on_changed) on_changed();
    });
  });
  return true;
}

void PreflopTreeEditorModel::answer(int choice) {
  if (!question_) return;
  const PfQuestion q = *question_;
  question_.reset();
  if (choice == 0) {
    std::vector<size_t> all = q.also;
    all.push_back(q.index);
    remove_now(all);
  } else if (choice == 2) {
    remove_now({q.index});
  } else {
    ++revision_;
    if (on_changed) on_changed();
  }
}

bool PreflopTreeEditorModel::reanchor(size_t index, size_t candidate) {
  if (!can_edit()) return false;
  for (const auto& s : stale_) {
    if (s.index != int(index) || candidate >= s.candidates.size()) continue;
    Draft next = draft_;
    next.edits = reanchored(draft_.edits, index, s.candidates[candidate]);
    stage(std::move(next), "Re-anchored edit #" + std::to_string(index + 1));
    return true;
  }
  return false;
}

bool PreflopTreeEditorModel::undo() {
  if (!can_edit() || past_.empty()) return false;
  future_.push_back(draft_);
  draft_ = past_.back();
  past_.pop_back();
  status_text_ = "Undid the last edit";
  ++revision_draft_;
  submit();
  return true;
}

bool PreflopTreeEditorModel::redo() {
  if (!can_edit() || future_.empty()) return false;
  past_.push_back(draft_);
  draft_ = future_.back();
  future_.pop_back();
  status_text_ = "Redid the edit";
  ++revision_draft_;
  submit();
  return true;
}

bool PreflopTreeEditorModel::clear_all() {
  if (!can_edit() || (draft_.edits.empty() && !draft_.open_limps)) return false;
  stage(Draft{}, "Cleared every tree edit");
  return true;
}

bool PreflopTreeEditorModel::revert() {
  if (!can_edit() || !dirty()) return false;
  stage(original_, "Back to the document's edits");
  return true;
}

}  // namespace gs::app
