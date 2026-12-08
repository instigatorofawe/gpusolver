// .pfref text fixtures (pfref.hpp; docs/design/mc5.md §4).
#include "gpusolver/pushfold/pfref.hpp"

#include <cinttypes>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "gpusolver/hand_classes.hpp"

namespace gs::pushfold {

namespace {

std::string fmt(const char* f, double x) {
  char buf[64];
  std::snprintf(buf, sizeof buf, f, x);
  return buf;
}

std::vector<std::string> split(std::string_view line) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t j = i;
    while (j < line.size() && line[j] != ' ' && line[j] != '\t') ++j;
    if (j > i) out.emplace_back(line.substr(i, j - i));
    i = j;
  }
  return out;
}

double num(const std::string& s, int line) {
  try {
    size_t pos = 0;
    const double v = std::stod(s, &pos);
    if (pos != s.size()) throw std::invalid_argument(s);
    return v;
  } catch (const std::exception&) {
    throw std::runtime_error("pfref line " + std::to_string(line) + ": not a number: " + s);
  }
}

std::string kv(const std::string& tok, const std::string& key, int line) {
  if (tok.rfind(key + "=", 0) != 0)
    throw std::runtime_error("pfref line " + std::to_string(line) + ": expected " + key + "=...");
  return tok.substr(key.size() + 1);
}

}  // namespace

double range_pct(std::span<const double> row, size_t k, size_t a) {
  double s = 0;
  for (int c = 0; c < kClasses; ++c) s += hand_class_size(c) * row[size_t(c) * k + a];
  return 100.0 * s / 1326.0;
}

std::string write_pfref(const Pfref& r) {
  std::ostringstream os;
  os << "gs.pfref/1\n";
  for (const auto& c : r.comments) os << "# " << c << "\n";
  os << "game seats=" << r.seats << " bb=" << r.bb << " sb=" << r.sb << " ante=" << r.ante
     << " ante_mode=" << r.ante_mode << "\n";
  os << "positions";
  for (const auto& p : r.positions) os << ' ' << p;
  os << "\nstacks_chips";
  for (const auto s : r.stacks_chips) os << ' ' << s;
  os << "\nterminal_model " << r.terminal_model << "\n";
  os << "tables " << r.tables << "\n";
  os << "solver " << r.solver << "\n";
  os << "source " << r.source << "\n";
  os << "unit " << r.unit << "\n";
  os << "nash_conv " << fmt("%.6e", r.nash_conv_bb) << "\n";
  os << "gain";
  for (const double g : r.gain_bb) os << ' ' << fmt("%.6e", g);
  os << "\nvalue";
  for (const double v : r.value_bb) os << ' ' << fmt("%.9f", v);
  os << "\n";
  for (const auto& d : r.decisions) {
    os << "decision " << d.index << " node " << d.node << " path " << d.path << " actor " << d.actor
       << " actions";
    for (const auto& a : d.actions) os << ' ' << a;
    os << "\nrange";
    for (const double x : d.range_pct) os << ' ' << fmt("%.4f", x);
    os << "\n";
    const size_t k = d.actions.size();
    for (size_t a = 0; a < k; ++a) {
      os << "p " << d.actions[a];
      for (int c = 0; c < kClasses; ++c) os << ' ' << fmt("%.9g", d.p[a * kClasses + size_t(c)]);
      os << "\n";
    }
    if (!d.ev.empty())
      for (size_t a = 0; a < k; ++a) {
        os << "ev " << d.actions[a];
        for (int c = 0; c < kClasses; ++c) os << ' ' << fmt("%.5e", d.ev[a * kClasses + size_t(c)]);
        os << "\n";
      }
  }
  os << "end\n";
  return os.str();
}

Pfref parse_pfref(std::string_view text) {
  Pfref r;
  std::istringstream in{std::string(text)};
  std::string line;
  int ln = 0;
  bool header = false, ended = false;
  PfrefDecision* cur = nullptr;
  auto fail = [&](const std::string& what) {
    throw std::runtime_error("pfref line " + std::to_string(ln) + ": " + what);
  };
  while (std::getline(in, line)) {
    ++ln;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    if (!header) {
      if (line != "gs.pfref/1") fail("expected gs.pfref/1");
      header = true;
      continue;
    }
    if (line[0] == '#') {
      r.comments.push_back(line.size() > 2 ? line.substr(2) : "");
      continue;
    }
    const auto t = split(line);
    const std::string& key = t[0];
    if (ended) fail("content after end");
    if (key == "game") {
      if (t.size() != 6) fail("game needs seats, bb, sb, ante, ante_mode");
      r.seats = int(num(kv(t[1], "seats", ln), ln));
      r.bb = int64_t(num(kv(t[2], "bb", ln), ln));
      r.sb = int64_t(num(kv(t[3], "sb", ln), ln));
      r.ante = int64_t(num(kv(t[4], "ante", ln), ln));
      r.ante_mode = kv(t[5], "ante_mode", ln);
    } else if (key == "positions") {
      r.positions.assign(t.begin() + 1, t.end());
    } else if (key == "stacks_chips") {
      for (size_t i = 1; i < t.size(); ++i) r.stacks_chips.push_back(int64_t(num(t[i], ln)));
    } else if (key == "terminal_model" || key == "tables" || key == "solver" || key == "source" ||
               key == "unit") {
      const std::string rest = line.size() > key.size() ? line.substr(key.size() + 1) : "";
      if (key == "terminal_model") r.terminal_model = rest;
      if (key == "tables") r.tables = rest;
      if (key == "solver") r.solver = rest;
      if (key == "source") r.source = rest;
      if (key == "unit") r.unit = rest;
    } else if (key == "nash_conv") {
      if (t.size() != 2) fail("nash_conv needs one number");
      r.nash_conv_bb = num(t[1], ln);
    } else if (key == "gain" || key == "value") {
      auto& v = key == "gain" ? r.gain_bb : r.value_bb;
      for (size_t i = 1; i < t.size(); ++i) v.push_back(num(t[i], ln));
    } else if (key == "decision") {
      if (t.size() < 10 || t[2] != "node" || t[4] != "path" || t[6] != "actor" || t[8] != "actions")
        fail("decision <i> node <id> path <p> actor <pos> actions <tokens>");
      r.decisions.emplace_back();
      cur = &r.decisions.back();
      cur->index = int32_t(num(t[1], ln));
      cur->node = int32_t(num(t[3], ln));
      cur->path = t[5];
      cur->actor = t[7];
      cur->actions.assign(t.begin() + 9, t.end());
    } else if (key == "range") {
      if (!cur) fail("range before decision");
      for (size_t i = 1; i < t.size(); ++i) cur->range_pct.push_back(num(t[i], ln));
      if (cur->range_pct.size() != cur->actions.size()) fail("one range % per action");
    } else if (key == "p" || key == "ev") {
      if (!cur) fail(key + " before decision");
      if (t.size() != 2 + kClasses) fail(key + " needs a token and 169 numbers");
      const size_t k = cur->actions.size();
      auto& v = key == "p" ? cur->p : cur->ev;
      if (v.empty()) v.assign(k * kClasses, 0.0);
      size_t a = k;
      for (size_t i = 0; i < k; ++i)
        if (cur->actions[i] == t[1]) a = i;
      if (a == k) fail("unknown action " + t[1]);
      for (int c = 0; c < kClasses; ++c) v[a * kClasses + size_t(c)] = num(t[2 + size_t(c)], ln);
    } else if (key == "end") {
      ended = true;
    } else {
      fail("unknown key " + key);
    }
  }
  if (!header) throw std::runtime_error("pfref: empty file");
  if (!ended) throw std::runtime_error("pfref: missing end");
  if (r.seats < 2 || r.positions.size() != size_t(r.seats) || r.stacks_chips.size() != size_t(r.seats) ||
      r.gain_bb.size() != size_t(r.seats) || r.value_bb.size() != size_t(r.seats))
    throw std::runtime_error("pfref: seats, positions, stacks, gains and values disagree");
  for (const auto& d : r.decisions)
    if (d.p.size() != d.actions.size() * kClasses)
      throw std::runtime_error("pfref: decision " + std::to_string(d.index) + " lacks p rows");
  return r;
}

Pfref read_pfref_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open " + path);
  std::stringstream ss;
  ss << in.rdbuf();
  return parse_pfref(ss.str());
}

rules::RulesSpot spot_of(const Pfref& r) {
  rules::RulesSpot s;
  s.chip_unit = 1;
  s.bb = r.bb;
  s.sb = r.sb;
  s.ante = r.ante;
  s.ante_mode = r.ante_mode == "each" ? rules::AnteMode::kEach
                : r.ante_mode == "bb" ? rules::AnteMode::kBb
                                      : rules::AnteMode::kNone;
  s.ids = r.positions;
  s.stacks = r.stacks_chips;
  rules::PreflopRule rule;
  rule.allow = rules::kAllowFold | rules::kAllowAllIn;
  s.preflop.push_back(rule);
  return s;
}

Pfref make_pfref(const rules::PreflopTree& tree, std::span<const double> profile, const Evaluation& ev,
                 TerminalModel model, std::string tables, std::string solver, std::string source,
                 bool with_ev) {
  const rules::RulesSpot& sp = tree.spot();
  Pfref r;
  r.seats = tree.seats();
  r.bb = sp.bb;
  r.sb = sp.sb;
  r.ante = sp.ante;
  r.ante_mode = sp.ante_mode == rules::AnteMode::kEach ? "each"
                : sp.ante_mode == rules::AnteMode::kBb ? "bb"
                                                       : "none";
  r.positions = tree.positions();
  r.stacks_chips = sp.stacks;
  r.terminal_model = terminal_model_name(model);
  r.tables = std::move(tables);
  r.solver = std::move(solver);
  r.source = std::move(source);
  r.nash_conv_bb = ev.nash_conv_bb;
  r.gain_bb = ev.gain_bb;
  r.value_bb = ev.value_bb;
  const auto& dec = tree.decision_nodes();
  for (size_t d = 0; d < dec.size(); ++d) {
    const int32_t id = dec[d];
    const auto edges = tree.edges(id);
    const size_t k = edges.size();
    PfrefDecision pd;
    pd.index = int32_t(d);
    pd.node = id;
    pd.path = tree.path(id);
    pd.actor = tree.positions()[size_t(tree.node(id).actor)];
    for (const auto& e : edges) pd.actions.push_back(rules::PreflopTree::token(e));
    const size_t base = size_t(tree.action_offset(int32_t(d))) * kClasses;
    const auto row = profile.subspan(base, kClasses * k);
    pd.p.assign(k * kClasses, 0.0);
    if (with_ev) pd.ev.assign(k * kClasses, 0.0);
    for (size_t a = 0; a < k; ++a) {
      pd.range_pct.push_back(range_pct(row, k, a));
      for (int c = 0; c < kClasses; ++c) {
        pd.p[a * kClasses + size_t(c)] = row[size_t(c) * k + a];
        if (with_ev) pd.ev[a * kClasses + size_t(c)] = ev.action_value_bb[base + size_t(c) * k + a];
      }
    }
    r.decisions.push_back(std::move(pd));
  }
  return r;
}

std::vector<double> profile_of(const Pfref& r, const rules::PreflopTree& tree) {
  const auto& dec = tree.decision_nodes();
  std::vector<double> p(dec.empty() ? 0 : size_t(tree.action_offset(int32_t(dec.size()))) * kClasses, 0.0);
  for (size_t d = 0; d < dec.size(); ++d) {
    const int32_t id = dec[d];
    const std::string path = tree.path(id);
    const PfrefDecision* pd = nullptr;
    for (const auto& x : r.decisions)
      if (x.path == path) pd = &x;
    if (!pd) throw std::runtime_error("pfref: no decision at path " + path);
    const auto edges = tree.edges(id);
    const size_t k = edges.size();
    if (pd->actions.size() != k) throw std::runtime_error("pfref: actions differ at " + path);
    for (size_t a = 0; a < k; ++a)
      if (pd->actions[a] != rules::PreflopTree::token(edges[a]))
        throw std::runtime_error("pfref: action " + pd->actions[a] + " differs at " + path);
    const size_t base = size_t(tree.action_offset(int32_t(d))) * kClasses;
    for (int c = 0; c < kClasses; ++c)
      for (size_t a = 0; a < k; ++a) p[base + size_t(c) * k + a] = pd->p[a * kClasses + size_t(c)];
  }
  return p;
}

}  // namespace gs::pushfold
