#include "gpusolver/pfs_ref.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace gs {

namespace {

std::vector<std::string_view> split_ws(std::string_view s) {
  std::vector<std::string_view> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r')) ++i;
    size_t j = i;
    while (j < s.size() && s[j] != ' ' && s[j] != '\t' && s[j] != '\r') ++j;
    if (j > i) out.push_back(s.substr(i, j - i));
    i = j;
  }
  return out;
}

int player_of(std::string_view s) {
  if (s == "oop") return 0;
  if (s == "ip") return 1;
  return -1;
}

Street street_of(std::string_view s, bool& ok) {
  ok = true;
  if (s == "flop") return Street::kFlop;
  if (s == "turn") return Street::kTurn;
  if (s == "river") return Street::kRiver;
  ok = false;
  return Street::kRiver;
}

}  // namespace

TreeConfig PfsRef::tree_config() const {
  TreeConfig c;
  c.initial_street = initial;
  c.starting_pot = pot;
  c.effective_stack = stack;
  c.add_allin_threshold = add_allin;
  c.force_allin_threshold = force_allin;
  c.merging_threshold = merging;
  c.rake_rate = rake_rate;
  c.rake_cap = rake_cap;
  for (int s = street_index(initial); s < kNumStreets; ++s) {
    if (!has_sizes[s]) continue;
    for (int p = 0; p < 2; ++p)
      c.sizes[s][p] = BetSizeOptions::parse(sizes[s][2 * p], sizes[s][2 * p + 1]);
  }
  return c;
}

PfsRef parse_pfsref(std::istream& in, bool with_nodes) {
  PfsRef r;
  std::string line;
  int lineno = 0;
  bool ended = false;
  auto fail = [&](const std::string& m) {
    throw std::runtime_error("pfsref line " + std::to_string(lineno) + ": " + m);
  };
  auto to_int = [&](std::string_view s) {
    const std::string t(s);
    char* end = nullptr;
    const long v = std::strtol(t.c_str(), &end, 10);
    if (end == t.c_str() || *end) fail("bad integer '" + t + "'");
    return int(v);
  };
  auto to_double = [&](std::string_view s) {
    const std::string t(s);
    char* end = nullptr;
    const double v = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || *end) fail("bad number '" + t + "'");
    return v;
  };
  // Floats after the first `skip` tokens, parsed straight from the line (strat lines are long).
  auto floats_after = [&](const std::string& l, int skip) {
    std::vector<float> v;
    const char* p = l.c_str();
    for (int k = 0; k < skip; ++k) {
      while (*p == ' ' || *p == '\t') ++p;
      while (*p && *p != ' ' && *p != '\t') ++p;
    }
    while (true) {
      while (*p == ' ' || *p == '\t' || *p == '\r') ++p;
      if (!*p) break;
      char* end = nullptr;
      const float x = std::strtof(p, &end);
      if (end == p) fail("bad float");
      v.push_back(x);
      p = end;
    }
    return v;
  };

  PfsRefNode* pending = nullptr;  // node waiting for its strat line
  while (std::getline(in, line)) {
    ++lineno;
    if (line.empty()) continue;
    const size_t sp = line.find_first_of(" \t");
    const std::string_view key = std::string_view(line).substr(0, sp);
    if (key == "strat") {
      if (!with_nodes) continue;
      if (!pending) fail("strat without a node");
      pending->strategy = floats_after(line, 1);
      const size_t n = r.hands[pending->player].size();
      if (pending->strategy.size() != pending->actions.size() * n) fail("strat has the wrong length");
      pending = nullptr;
      continue;
    }
    if (key == "node" && !with_nodes) continue;
    if (pending) fail("node without a strat line");
    const auto t = split_ws(line);
    if (key == "pfsref") {
      if (t.size() != 2) fail("bad header");
      r.version = to_int(t[1]);
      if (r.version != 1) fail("unsupported version");
    } else if (key == "spot") {
      if (t.size() >= 2) r.spot = std::string(t[1]);
    } else if (key == "board") {
      if (t.size() != 2) fail("bad board");
      r.board_text = std::string(t[1]);
      const auto c = parse_cards(t[1]);
      if (!c || c->size() < 3 || c->size() > 5) fail("bad board cards");
      r.board = *c;
    } else if (key == "initial") {
      bool ok = false;
      if (t.size() == 2) r.initial = street_of(t[1], ok);
      if (!ok) fail("bad initial street");
    } else if (key == "pot") {
      if (t.size() != 2) fail("bad pot");
      r.pot = to_int(t[1]);
    } else if (key == "stack") {
      if (t.size() != 2) fail("bad stack");
      r.stack = to_int(t[1]);
    } else if (key == "sizes") {
      bool ok = false;
      if (t.size() != 3) fail("bad sizes");
      const int s = street_index(street_of(t[1], ok));
      if (!ok) fail("bad sizes street");
      std::string_view rest = t[2];
      for (int k = 0; k < 4; ++k) {
        const size_t semi = rest.find(';');
        if ((k < 3) != (semi != std::string_view::npos)) fail("sizes need 4 ';'-separated fields");
        const std::string_view f = k < 3 ? rest.substr(0, semi) : rest;
        r.sizes[s][k] = f == "-" ? std::string() : std::string(f);
        if (k < 3) rest = rest.substr(semi + 1);
      }
      r.has_sizes[s] = true;
    } else if (key == "thresholds") {
      if (t.size() != 4) fail("bad thresholds");
      r.add_allin = to_double(t[1]);
      r.force_allin = to_double(t[2]);
      r.merging = to_double(t[3]);
    } else if (key == "rake") {
      if (t.size() != 3) fail("bad rake");
      r.rake_rate = to_double(t[1]);
      r.rake_cap = to_double(t[2]);  // "inf" = no cap
    } else if (key == "range") {
      const int p = t.size() == 3 ? player_of(t[1]) : -1;
      if (p < 0) fail("bad range");
      r.range[p] = std::string(t[2]);
    } else if (key == "hands") {
      const int p = t.size() >= 3 ? player_of(t[1]) : -1;
      if (p < 0) fail("bad hands");
      const int n = to_int(t[2]);
      if (int(t.size()) != 3 + n) fail("hand count mismatch");
      r.hands[p].clear();
      for (int k = 0; k < n; ++k) {
        const auto c = parse_cards(t[3 + k]);
        if (!c || c->size() != 2) fail("bad hole " + std::string(t[3 + k]));
        r.hands[p].push_back(Hole{(*c)[0], (*c)[1]});
      }
    } else if (key == "iterations") {
      if (t.size() != 2) fail("bad iterations");
      r.iterations = to_int(t[1]);
    } else if (key == "trace") {
      if (t.size() != 3) fail("bad trace");
      r.trace.emplace_back(to_int(t[1]), to_double(t[2]));
    } else if (key == "exploitability") {
      if (t.size() != 2) fail("bad exploitability");
      r.exploitability = to_double(t[1]);
    } else if (key == "ev") {
      const int p = t.size() == 3 ? player_of(t[1]) : -1;
      if (p < 0) fail("bad ev");
      r.ev[p] = to_double(t[2]);
    } else if (key == "hand_ev" || key == "hand_eq") {
      const int p = t.size() >= 2 ? player_of(t[1]) : -1;
      if (p < 0) fail("bad " + std::string(key));
      std::vector<float> v = floats_after(line, 2);
      const size_t n = r.hands[p].size();
      // Tolerate an explicit count before the values.
      if (v.size() == n + 1 && v[0] == float(n)) v.erase(v.begin());
      if (v.size() != n) fail(std::string(key) + " has the wrong length");
      (key == "hand_ev" ? r.hand_ev : r.hand_eq)[p] = std::move(v);
    } else if (key == "node") {
      if (t.size() < 4) fail("bad node");
      PfsRefNode nd;
      nd.path = std::string(t[1]);
      nd.player = to_int(t[2]);
      if (nd.player != 0 && nd.player != 1) fail("bad node player");
      const int k = to_int(t[3]);
      if (int(t.size()) != 4 + k) fail("node action count mismatch");
      for (int a = 0; a < k; ++a) nd.actions.emplace_back(t[4 + a]);
      r.nodes.push_back(std::move(nd));
      pending = &r.nodes.back();
    } else if (key == "end") {
      ended = true;
      break;
    }
    // Unknown keys are ignored.
  }
  if (pending) fail("node without a strat line");
  if (!ended) fail("missing 'end'");
  if (r.version != 1 || r.board.empty() || r.pot <= 0 || r.stack <= 0) fail("incomplete header");
  if (int(r.board.size()) != 3 + street_index(r.initial)) fail("board does not match the initial street");
  return r;
}

PfsRef read_pfsref(const std::string& path, bool with_nodes) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  return parse_pfsref(in, with_nodes);
}

}  // namespace gs
