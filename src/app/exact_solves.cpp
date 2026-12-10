#include "app/exact_solves.hpp"

#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>
#include <system_error>

#include "app/cards.hpp"
#include "app/live_seats.hpp"

namespace gs::app {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

std::vector<std::string> split_steps(const std::string& path) {
  std::vector<std::string> out;
  if (path.empty() || path == "-") return out;
  size_t pos = 0;
  for (;;) {
    const size_t end = path.find('/', pos);
    out.push_back(path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
    if (end == std::string::npos) break;
    pos = end + 1;
  }
  return out;
}
std::string bare(const std::string& step) {
  const size_t c = step.find(':');
  return c == std::string::npos ? step : step.substr(c + 1);
}
// The cards of a deal step "D<cards>", nullopt when malformed.
std::optional<std::vector<int>> deal_cards(const std::string& step) {
  const std::string s = bare(step);
  if (s.size() < 3 || s[0] != 'D' || (s.size() - 1) % 2 != 0) return std::nullopt;
  std::vector<int> cards;
  for (size_t i = 1; i + 2 <= s.size(); i += 2) {
    const auto c = parse_card(std::string_view(s).substr(i, 2));
    if (!c) return std::nullopt;
    cards.push_back(*c);
  }
  return cards;
}
int permute_card(int card, const SuitPerm& p) { return make_card(card_rank(card), p[size_t(card_suit(card))]); }

// The combo a permutation carries combo c to.
std::array<int, kNumCombos> combo_map(const SuitPerm& p) {
  std::array<int, kNumCombos> m{};
  const auto& t = combo_table();
  for (int c = 0; c < kNumCombos; ++c) m[size_t(c)] = combo_index(permute_card(t[size_t(c)].lo, p), permute_card(t[size_t(c)].hi, p));
  return m;
}
// Rows of 1326 entries each: row r's entry c moves to entry m[c].
template <class V>
void permute_rows(V& v, const std::array<int, kNumCombos>& m) {
  if (v.empty() || v.size() % size_t(kNumCombos) != 0) return;
  V out(v.size());
  for (size_t r = 0; r < v.size() / size_t(kNumCombos); ++r)
    for (int c = 0; c < kNumCombos; ++c)
      out[r * size_t(kNumCombos) + size_t(m[size_t(c)])] = v[r * size_t(kNumCombos) + size_t(c)];
  v = std::move(out);
}

double num_or(const json& o, const char* k, double fallback) {
  const auto it = o.find(k);
  return it != o.end() && it->is_number() ? it->get<double>() : fallback;
}
std::string str_or(const json& o, const char* k) {
  const auto it = o.find(k);
  return it != o.end() && it->is_string() ? it->get<std::string>() : std::string();
}

}  // namespace

std::optional<std::string> flop_decision_of(const std::string& path) {
  const std::vector<std::string> steps = split_steps(path);
  std::string out;
  for (size_t i = 0; i < steps.size(); ++i) {
    out += (i ? "/" : "") + steps[i];
    if (!bare(steps[i]).starts_with("D")) continue;
    const auto cards = deal_cards(steps[i]);
    if (!cards || cards->size() != 3) return std::nullopt;
    return out;
  }
  return std::nullopt;
}

bool exact_solve_applies(const gs::api::NodeView& node) {
  if (!postflop_node(node) || node.seats.size() < 2) return false;
  if (!flop_decision_of(node.header.path)) return false;
  // MC14: not in a three-way pot, even with two seats left after a postflop fold (the exact engine is heads-up).
  if (node.flags.pot_players > 2) return false;
  const bool terminal = node.header.kind == gs::api::NodeKind::kTerminalFold ||
                        node.header.kind == gs::api::NodeKind::kTerminalShowdown;
  return node.live_seats.size() == 2 || terminal;
}

std::string derived_from_of(const std::string& provenance_json) {
  const json p = json::parse(provenance_json.empty() ? "{}" : provenance_json, nullptr, false);
  if (!p.is_object()) return {};
  const auto it = p.find("derived_from");
  return it != p.end() && it->is_object() ? it->dump() : std::string();
}

std::optional<ExactLinkInfo> parse_exact_link(const std::string& derived_from_json) {
  const json d = json::parse(derived_from_json.empty() ? "null" : derived_from_json, nullptr, false);
  if (!d.is_object()) return std::nullopt;
  ExactLinkInfo l;
  l.solution_id = str_or(d, "solution_id");
  l.source_spot_key = str_or(d, "source_spot_key");
  l.path = str_or(d, "path");
  l.root = str_or(d, "root");
  l.board = str_or(d, "board");
  if (!flop_decision_of(l.path)) return std::nullopt;
  if (const auto it = d.find("seat_ids"); it != d.end() && it->is_array())
    for (const json& s : *it)
      if (s.is_string()) l.seat_ids.push_back(s.get<std::string>());
  if (const auto t = d.find("translation"); t != d.end() && t->is_object())
    if (const auto m = t->find("suit_map"); m != t->end() && m->is_array() && m->size() == 4) {
      gs::api::U8Vec v;
      for (const json& x : *m) v.push_back(uint8_t(x.is_number_integer() ? x.get<int>() : 255));
      if (const auto p = suit_perm_of(v)) l.suit_map = *p;
    }
  return l;
}

std::string relink(const std::string& derived_from_json, const std::string& flop_decision, const SuitPerm& suit_map) {
  json d = json::parse(derived_from_json.empty() ? "null" : derived_from_json, nullptr, false);
  if (!d.is_object() || !flop_decision_of(flop_decision)) return {};
  const std::vector<std::string> steps = split_steps(flop_decision);
  if (steps.empty()) return {};
  std::string board = bare(steps.back()).substr(1);
  d["path"] = flop_decision;
  d["board"] = board;
  json t = d.contains("translation") && d["translation"].is_object() ? d["translation"] : json::object();
  t["prefix"] = flop_decision;
  t["suit_map"] = json::array({suit_map[0], suit_map[1], suit_map[2], suit_map[3]});
  d["translation"] = t;
  return d.dump();
}

SuitPerm identity_suits() { return {0, 1, 2, 3}; }

SuitPerm inverse_suits(const SuitPerm& p) {
  SuitPerm q{};
  for (uint8_t s = 0; s < 4; ++s) q[p[s] & 3] = s;
  return q;
}

std::optional<SuitPerm> suit_perm_of(const gs::api::U8Vec& v) {
  if (v.size() != 4) return std::nullopt;
  SuitPerm p{};
  std::array<bool, 4> seen{};
  for (size_t s = 0; s < 4; ++s) {
    if (v[s] > 3 || seen[v[s]]) return std::nullopt;
    seen[v[s]] = true;
    p[s] = v[s];
  }
  return p;
}

bool is_identity(const SuitPerm& p) { return p == identity_suits(); }

gs::api::NodeView permute_node_suits(const gs::api::NodeView& v, const SuitPerm& p) {
  if (is_identity(p)) return v;
  gs::api::NodeView out = v;
  const auto m = combo_map(p);
  permute_rows(out.present, m);
  permute_rows(out.reach, m);
  permute_rows(out.strategy, m);
  permute_rows(out.ev, m);
  permute_rows(out.equity, m);
  permute_rows(out.eqr, m);
  permute_rows(out.action_ev, m);
  permute_rows(out.matchups, m);
  permute_rows(out.made_category, m);
  permute_rows(out.draw_flags, m);
  permute_rows(out.bucket, m);
  for (auto& c : out.header.board) c = permute_card(c, p);
  return out;
}

std::vector<ExactSolveRecord> library_exact_solves(gs::api::Store& store, const std::string& spot_key) {
  std::vector<ExactSolveRecord> out;
  if (spot_key.empty()) return out;
  const json q = {{"schema", "gs.store.query/1"},
                  {"spot_key", spot_key},
                  {"include_missing", false},
                  {"include", json::array({"spot", "provenance"})},
                  {"limit", 100}};
  const json list = json::parse(store.list_json(q.dump()), nullptr, false);
  if (!list.is_object() || !list.contains("records") || !list["records"].is_array()) return out;
  for (const json& r : list["records"]) {
    if (!r.is_object() || r.value("missing", false)) continue;
    if (str_or(r, "engine") != "hu_postflop") continue;
    ExactSolveRecord e;
    e.spot_key = str_or(r, "spot_key");
    e.solution_id = str_or(r, "solution_id");
    e.save_mode = str_or(r, "save_mode");
    e.iterations = int64_t(num_or(r, "iterations", 0));
    if (const auto it = r.find("exploitability_pct"); it != r.end() && it->is_number()) e.exploitability_pct = it->get<double>();
    if (const auto it = r.find("spot"); it != r.end() && it->is_object()) e.spot_json = it->dump();
    if (const auto it = r.find("provenance"); it != r.end() && it->is_object())
      if (const auto d = it->find("derived_from"); d != it->end() && d->is_object()) e.derived_from_json = d->dump();
    if (const auto f = r.find("files"); f != r.end() && f->is_array())
      for (const json& x : *f) {
        if (!x.is_object() || x.value("missing", false)) continue;
        std::error_code ec;
        const fs::path p = str_or(x, "path");
        if (!p.empty() && fs::exists(p, ec)) {
          e.file = p;
          break;
        }
      }
    if (e.file.empty() || e.spot_json.empty()) continue;
    out.push_back(std::move(e));
  }
  // Least exploitable first; the store lists newest first, and the sort keeps that order among equals.
  std::stable_sort(out.begin(), out.end(), [](const ExactSolveRecord& a, const ExactSolveRecord& b) {
    if (a.exploitability_pct.has_value() != b.exploitability_pct.has_value()) return a.exploitability_pct.has_value();
    return a.exploitability_pct && *a.exploitability_pct < *b.exploitability_pct;
  });
  return out;
}

void set_blueprint_root(RootValues& r, const gs::api::NodeView& n) {
  if (!n.status.ok()) return;
  const gs::api::NodeView v = two_seat_view(n);
  if (v.seats.size() != 2) return;
  r.seats = {v.seats[0].id, v.seats[1].id};
  r.pot = double(v.header.pot);
  if (v.seat_ev.size() == 2) r.blueprint_ev = v.seat_ev;
  if (v.seat_equity.size() == 2) r.blueprint_equity = v.seat_equity;
  r.blueprint_estimated = v.values_estimated;
}

void set_exact_root(RootValues& r, const gs::api::NodeView& n) {
  if (!n.status.ok() || n.seats.size() != 2) return;
  if (r.seats.empty()) r.seats = {n.seats[0].id, n.seats[1].id};
  if (r.pot <= 0) r.pot = double(n.header.pot);
  if (n.seat_ev.size() == 2) r.exact_ev = n.seat_ev;
  if (n.seat_equity.size() == 2) r.exact_equity = n.seat_equity;
}

std::string root_values_text(const RootValues& r, const NumberFormat& f) {
  if (r.seats.size() != 2 || (!r.has_blueprint() && !r.has_exact())) return {};
  std::string s = "Root EV, blueprint";
  s += r.has_blueprint() && r.blueprint_estimated ? " (≈)" : "";
  s += " → exact:";
  for (size_t i = 0; i < 2; ++i) {
    const std::string b = r.has_blueprint() ? f.ev(r.blueprint_ev[i], r.pot) : "–";
    const std::string e = r.has_exact() ? f.ev(r.exact_ev[i], r.pot) : "–";
    s += std::string(i ? " ·" : "") + " " + r.seats[i] + " " + b + " → " + e;
  }
  return s;
}

std::string exact_document_name(const std::string& board, const std::string& root_path) {
  std::string line = root_path.empty() || root_path == "-" ? std::string("root") : root_path;
  return board + " exact (" + line + ")";
}

}  // namespace gs::app
